/* SPDX-License-Identifier: GPL-3.0-only
   Handle index adapted 2026-12-26 from andyli386/nvidia-macos-driver, commit
   722c8ee251859793de8d385808dff48e287006fc. See NOTICE for provenance. */
/* nvmtl_mem.h - every VkDeviceMemory this process allocates, with its base GPU address, for a fault report.

   NVK maps a device memory once: a buffer bound at offset 0 answers the memory's base address, and an image bound at
   offset O lives at base + O. So a fault address resolves to a memory (which kind of allocation, how large, created
   and died when) and, through the image binds recorded, to the image at that offset - the part the buffer registry
   cannot see. Pure over its own state; tools/test_slots.c proves it. */
#ifndef NVMTL_MEM_H
#define NVMTL_MEM_H
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct { const void *mem; uint64_t base, size, seq, died; uint32_t type; char kind[40]; } nvmtl_mm_entry;
typedef struct {
    nvmtl_mm_entry *e; uint32_t n, cap; uint64_t live, unbased;
    /* Memory handle -> newest record, including dead records. Store indices, not pointers: e can move. */
    uint32_t *by_mem; uint32_t by_mem_cap, by_mem_used, indexed, retry_at;
} nvmtl_mm_state;
typedef struct { const void *img, *mem; uint64_t off; } nvmtl_mb_entry;
enum { NVMTL_MB_N = 4096 };
typedef struct { nvmtl_mb_entry e[NVMTL_MB_N]; uint32_t n; } nvmtl_mb_state;   /* the last image binds: image -> memory + offset */

/* "ALIVE" or "DIED at seq N" */
static inline const char *nvmtl_mm_liveness(uint64_t died, char *buf, size_t cap) { if (died) snprintf(buf, cap, "DIED at seq %llu", (unsigned long long)died); else snprintf(buf, cap, "ALIVE"); return buf; }
static inline uint32_t nvmtl_mm_hash(const void *mem)
{
    uint64_t x = (uint64_t)(uintptr_t)mem;
    x ^= x >> 30; x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27; x *= UINT64_C(0x94d049bb133111eb);
    return (uint32_t)(x ^ (x >> 31));
}
static inline int nvmtl_mm_index_grow(nvmtl_mm_state *s)
{
    if (s->by_mem_cap > UINT32_MAX / 2) return 0;
    const uint32_t cap = s->by_mem_cap ? s->by_mem_cap * 2 : 256;
    const size_t bytes = (size_t)cap * sizeof(uint32_t);
    if (bytes / sizeof(uint32_t) != cap) return 0;
    uint32_t *index = (uint32_t *)calloc(cap, sizeof *index);
    if (!index) return 0;
    for (uint32_t i = 0; i < s->by_mem_cap; i++) if (s->by_mem[i]) {
        const uint32_t record = s->by_mem[i];
        uint32_t slot = nvmtl_mm_hash(s->e[record - 1].mem) & (cap - 1);
        while (index[slot]) slot = (slot + 1) & (cap - 1);
        index[slot] = record;
    }
    free(s->by_mem); s->by_mem = index; s->by_mem_cap = cap;
    return 1;
}
static inline int nvmtl_mm_index_record(nvmtl_mm_state *s, uint32_t record)
{
    if (!s->by_mem && !nvmtl_mm_index_grow(s)) return 0;
    const void *mem = s->e[record - 1].mem;
    uint32_t slot = nvmtl_mm_hash(mem) & (s->by_mem_cap - 1);
    while (s->by_mem[slot] && s->e[s->by_mem[slot] - 1].mem != mem)
        slot = (slot + 1) & (s->by_mem_cap - 1);
    if (s->by_mem[slot]) { s->by_mem[slot] = record; return 1; }
    if (s->by_mem_used >= s->by_mem_cap - s->by_mem_cap / 4) {
        if (!nvmtl_mm_index_grow(s)) return 0;
        slot = nvmtl_mm_hash(mem) & (s->by_mem_cap - 1);
        while (s->by_mem[slot]) slot = (slot + 1) & (s->by_mem_cap - 1);
    }
    s->by_mem[slot] = record; s->by_mem_used++;
    return 1;
}
static inline void nvmtl_mm_index_add(nvmtl_mm_state *s)
{
    /* A failed resize leaves a valid indexed prefix. Back off for 128 appends
       under memory pressure, then catch up in small batches under g_mm_lock.
       The tail is always searched first, including reused handles. */
    if (s->n < s->retry_at) return;
    for (unsigned i = 0; i < 512 && s->indexed < s->n; i++) {
        if (!nvmtl_mm_index_record(s, s->indexed + 1)) {
            s->retry_at = s->n + 128;  /* record capacity is at most 2^31 */
            return;
        }
        s->indexed++;
    }
}
static inline uint32_t nvmtl_mm_add(nvmtl_mm_state *s, const void *mem, uint64_t base, uint64_t size, uint32_t type, const char *kind, uint64_t seq)
{
    if (!mem) return 0;
    if (s->n == s->cap) {
        if (s->cap > UINT32_MAX / 2) return 0;
        const uint32_t cap = s->cap ? s->cap * 2 : 1024;
        const size_t bytes = (size_t)cap * sizeof(nvmtl_mm_entry);
        if (bytes / sizeof(nvmtl_mm_entry) != cap) return 0;
        nvmtl_mm_entry *e = (nvmtl_mm_entry *)realloc(s->e, bytes);
        if (!e) return 0;
        s->e = e; s->cap = cap;
    }
    nvmtl_mm_entry *e = &s->e[s->n++];
    e->mem = mem; e->base = base; e->size = size; e->type = type; e->seq = seq; e->died = 0;
    const char *label = kind ? kind : "?";
    const size_t length = strlen(label);
    if (length < sizeof e->kind) memcpy(e->kind, label, length + 1);
    else { memcpy(e->kind, label, sizeof e->kind - 1); e->kind[sizeof e->kind - 1] = 0; }
    s->live++; if (!base) s->unbased++;
    return s->n;
}
/* A diagnostic lookup must not allocate. The newest record wins, including
   dead entries and reused handles in a not-yet-indexed tail. */
static inline nvmtl_mm_entry *nvmtl_mm_by_mem(const nvmtl_mm_state *s, const void *mem)
{
    if (!mem) return NULL;
    for (uint32_t i = s->n; i-- > s->indexed;)
        if (s->e[i].mem == mem) return &s->e[i];
    if (!s->by_mem) return NULL;
    uint32_t slot = nvmtl_mm_hash(mem) & (s->by_mem_cap - 1);
    while (s->by_mem[slot]) {
        nvmtl_mm_entry *e = &s->e[s->by_mem[slot] - 1];
        if (e->mem == mem) return e;
        slot = (slot + 1) & (s->by_mem_cap - 1);
    }
    return NULL;
}

/* Keep allocation and rehashing out of the inline append / immediate-free path. */
static __attribute__((noinline)) nvmtl_mm_entry *nvmtl_mm_cold(nvmtl_mm_state *s, const void *mem)
{
    if (s->indexed < s->n) nvmtl_mm_index_add(s);
    return nvmtl_mm_by_mem(s, mem);
}

/* Used under g_mm_lock for image binds and frees. Probe in groups of four.
   Short-lived objects never need a table. After a miss in the newest 24
   records start indexing, then check only the newest group before the table. */
static inline nvmtl_mm_entry *nvmtl_mm_lookup(nvmtl_mm_state *s, const void *mem)
{
    if (!mem) return NULL;
    uint32_t i = s->n;
    if (!i) return NULL;
    nvmtl_mm_entry *p = &s->e[i - 1];
    if (p->mem == mem) return p;
    while (i >= 4) {
        if (p[-1].mem == mem) return p - 1;
        if (p[-2].mem == mem) return p - 2;
        if (p[-3].mem == mem) return p - 3;
        i -= 4;
        if (!i) return NULL;
        if (s->by_mem || s->n - i == 24) return nvmtl_mm_cold(s, mem);
        p -= 4;
        if (p->mem == mem) return p;
    }
    while (--i) if ((--p)->mem == mem) return p;
    return NULL;
}
static inline void nvmtl_mm_died(nvmtl_mm_state *s, const void *mem, uint64_t seq)
{
    nvmtl_mm_entry *e = nvmtl_mm_lookup(s, mem);
    if (e && !e->died) { e->died = seq ? seq : 1; s->live--; }
}
/* the newest memory, live or dead, whose base range held addr - or NULL: no memory this process mapped */
static inline const nvmtl_mm_entry *nvmtl_mm_at(const nvmtl_mm_state *s, uint64_t addr)
{
    for (uint32_t i = s->n; i-- > 0;) { const nvmtl_mm_entry *e = &s->e[i]; if (e->base && addr >= e->base && addr < e->base + e->size) return e; }
    return NULL;
}
static inline void nvmtl_mm_describe(const nvmtl_mm_state *s, uint64_t addr, char *line, size_t cap)
{
    const nvmtl_mm_entry *e = nvmtl_mm_at(s, addr);
    if (!e) { snprintf(line, cap, "0x%llx is in no memory this process ever mapped (%u memories, %llu without a base address)", (unsigned long long)addr, s->n, (unsigned long long)s->unbased); return; }
    char lv[40]; nvmtl_mm_liveness(e->died, lv, sizeof lv);
    snprintf(line, cap, "0x%llx = %s memory %p (base 0x%llx, size %llu, created seq %llu, %s) + offset %llu", (unsigned long long)addr, e->kind, e->mem,
             (unsigned long long)e->base, (unsigned long long)e->size, (unsigned long long)e->seq, lv, (unsigned long long)(addr - e->base));
}
static inline uint32_t nvmtl_mm_dump(const nvmtl_mm_state *s, FILE *f)
{
    for (uint32_t i = 0; i < s->n; i++) { const nvmtl_mm_entry *e = &s->e[i];
        fprintf(f, "memory %s mem %p base 0x%llx size %llu type %u seq %llu died %llu\n", e->kind, e->mem, (unsigned long long)e->base, (unsigned long long)e->size, e->type,
                (unsigned long long)e->seq, (unsigned long long)e->died); }
    return s->n;
}

static inline void nvmtl_mb_note(nvmtl_mb_state *s, const void *img, const void *mem, uint64_t off)
{
    nvmtl_mb_entry *e = &s->e[s->n % NVMTL_MB_N]; e->img = img; e->mem = mem; e->off = off; s->n++;
}
/* the newest bind of an image handle: its memory and offset; 0 when the ring no longer holds it */
static inline int nvmtl_mb_find(const nvmtl_mb_state *s, const void *img, const void **mem, uint64_t *off)
{
    const uint32_t n = s->n < NVMTL_MB_N ? s->n : NVMTL_MB_N;
    for (uint32_t k = 0; k < n; k++) { const nvmtl_mb_entry *e = &s->e[(s->n - 1 - k) % NVMTL_MB_N]; if (e->img == img) { *mem = e->mem; *off = e->off; return 1; } }
    return 0;
}
#endif
