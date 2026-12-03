/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* Kernel heap: size-class slabs for small objects, whole contiguous pages for
 * large ones. All memory comes from the direct map, so there is no separate
 * kernel virtual allocator. Slab pages are never returned to the frame
 * allocator (they are reused through the per-class free lists). */
#include "kernel.h"

#define HDR_SIZE 16
#define MAGIC_SLAB  0x51AB0C8Eu
#define MAGIC_LARGE 0x1A46E0C8u
#define MAGIC_FREE  0xDEADF4EEu

struct hdr { uint32_t magic, cls_or_pages; uint64_t pad; };
struct freeobj { struct freeobj *next; };

static const uint32_t class_size[] = { 32, 64, 128, 256, 512, 1024, 2048 };
#define NCLASS (sizeof class_size / sizeof class_size[0])
static struct freeobj *freelist[NCLASS];
static ntos_spinlock heap_lock = SPINLOCK_INIT;

void heap_init(void) {}

static int class_for(size_t total)
{
    for (unsigned i = 0; i < NCLASS; i++)
        if (total <= class_size[i]) return (int)i;
    return -1;
}

void *kmalloc(size_t size)
{
    size_t total = size + HDR_SIZE;
    if (total < size) return 0;
    int c = class_for(total);
    if (c >= 0) {
        spin_lock(&heap_lock);
        if (!freelist[c]) {
            paddr_t p = pmm_alloc();
            if (!p) { spin_unlock(&heap_lock); return 0; }
            uint8_t *page = P2V(p);
            for (uint32_t off = 0; off + class_size[c] <= PAGE_SIZE; off += class_size[c]) {
                struct hdr *h = (struct hdr *)(page + off);
                h->magic = MAGIC_FREE; h->cls_or_pages = (uint32_t)c;
                struct freeobj *o = (struct freeobj *)(h + 1);
                o->next = freelist[c];
                freelist[c] = o;
            }
        }
        struct freeobj *o = freelist[c];
        freelist[c] = o->next;
        spin_unlock(&heap_lock);
        struct hdr *h = (struct hdr *)o - 1;
        h->magic = MAGIC_SLAB;
        return o;
    }
    size_t pages = (total + PAGE_SIZE - 1) / PAGE_SIZE;
    paddr_t p = pmm_alloc_contig(pages, 1, 0);
    if (!p) return 0;
    struct hdr *h = P2V(p);
    h->magic = MAGIC_LARGE; h->cls_or_pages = (uint32_t)pages;
    return h + 1;
}

void *kzalloc(size_t size)
{
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

void kfree(void *p)
{
    if (!p) return;
    struct hdr *h = (struct hdr *)p - 1;
    if (h->magic == MAGIC_SLAB) {
        uint32_t c = h->cls_or_pages;
        h->magic = MAGIC_FREE;
        spin_lock(&heap_lock);
        ((struct freeobj *)p)->next = freelist[c];
        freelist[c] = p;
        spin_unlock(&heap_lock);
    } else if (h->magic == MAGIC_LARGE) {
        size_t pages = h->cls_or_pages;
        h->magic = MAGIC_FREE;
        pmm_free(V2P(h), pages);
    } else {
        panic("kfree: bad or double free of %p (magic %x)", p, h->magic);
    }
}

void *dma_alloc(size_t size, size_t align, paddr_t *phys)
{
    size_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    size_t ap = align > PAGE_SIZE ? align / PAGE_SIZE : 1;
    paddr_t p = pmm_alloc_contig(pages, ap, 4 * GIB);     /* 32-bit DMA devices must work */
    if (!p) return 0;
    void *v = P2V(p);
    memset(v, 0, pages * PAGE_SIZE);
    if (phys) *phys = p;
    return v;
}

/* x86 DMA is cache-coherent, so ordinary write-back direct-map memory is safe for devices. */
void dma_free(void *virt, size_t size)
{
    pmm_free(V2P(virt), (size + PAGE_SIZE - 1) / PAGE_SIZE);
}
