/* SPDX-License-Identifier: GPL-3.0-only
   Compile against either revision's real header using tools/bench_driver_cpu.py.
   Keep the workload and timing region identical. No GPU, I/O or driver calls. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <inttypes.h>
#include <time.h>
#include "nvmtl_mem.h"

static uint64_t ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}
static const char *volatile allocation_site = "nvmtl_vk_buffer_create";
static const void *handle(uint32_t id) { return (const void *)((uintptr_t)(id + 1) << 8); }

/* Consume every field of the full history outside the timed region. Otherwise
   an optimizer can delete most of a short-lived allocation when its label is known. */
static __attribute__((noinline)) uint64_t digest(const nvmtl_mm_state *s)
{
    uint64_t sum = s->live + s->unbased;
    for (uint32_t i = 0; i < s->n; i++) {
        const nvmtl_mm_entry *e = &s->e[i];
        sum = sum * 31 + (uintptr_t)e->mem + e->base + e->size + e->seq + e->died + e->type;
        for (const unsigned char *p = (const unsigned char *)e->kind; *p; p++)
            sum = sum * 31 + *p;
    }
    return sum;
}

static void report(nvmtl_mm_state *s, const char *name, uint32_t n, uint64_t elapsed, uint64_t sum)
{
    size_t extra = 0;
#ifdef HAS_MEMORY_INDEX
    extra = sizeof(*s->by_mem) * s->by_mem_cap;
    free(s->by_mem);
#endif
    printf("%s,%u,%" PRIu64 ",%" PRIu64 ",%zu\n", name, n, elapsed, sum, extra);
    free(s->e);
}

/* An allocation followed by its own free or by an older buffer leaving a FIFO.
   Reserve and touch history pages before the timer to avoid measuring page faults.
   Index construction, growth and normal recording of allocation sites are timed. */
static inline __attribute__((always_inline)) void churn(const char *name, uint32_t window, uint32_t n, int literal)
{
    nvmtl_mm_state s = {0};
    s.e = malloc((size_t)n * sizeof *s.e);
    if (!s.e) abort();
    s.cap = n;
    for (size_t j = 0; j < (size_t)n * sizeof *s.e; j += 4096)
        ((volatile unsigned char *)s.e)[j] = 0;
    uint64_t start = ns();
    for (uint32_t i = 0; i < n; i++) {
        if (window && i >= window) nvmtl_mm_died(&s, handle(i % window), i);
        const void *mem = handle(window ? i % window : i & 255u);
        if (!nvmtl_mm_add(&s, mem, (uint64_t)i << 16, 4096, 1, literal ? "nvmtl_vk_buffer_create" : allocation_site, i)) abort();
        if (!window) nvmtl_mm_died(&s, mem, i + 1);
    }
    uint64_t dt = ns() - start;
    assert(s.live == window);
    report(&s, name, n, dt, digest(&s));
}

/* 128 persistent allocations, then a run of temporary allocations. A placed image
   can refer to an old heap even when the latest allocations are short-lived. */
static void lookup(const char *name, uint32_t history, uint32_t n, int recent, int warm)
{
    nvmtl_mm_state s = {0};
    for (uint32_t i = 0; i < history; i++) {
        if (!nvmtl_mm_add(&s, handle(i), (uint64_t)(i + 1) << 16, 4096, 1, "heap", i + 1)) abort();
        if (i >= 128 && i + 1 < history) nvmtl_mm_died(&s, handle(i), i + 1);
    }
    const void *volatile requests[128];
    for (uint32_t i = 0; i < 128; i++) requests[i] = handle(recent ? history - 1 : (i * 73u) & 127u);
    /* Distinguish the first batch (including all lazy construction) from
       repeated queries after the history has already been searched. */
    if (warm) {
        for (uint32_t i = 0; i < 256; i++) {
#ifdef DEMAND
            nvmtl_mm_entry *e = nvmtl_mm_lookup(&s, requests[i & 127u]);
#else
            nvmtl_mm_entry *e = nvmtl_mm_by_mem(&s, requests[i & 127u]);
#endif
            if (!e || e->died) abort();
        }
    }
    uint64_t sum, start = ns(), dt;
    uint32_t repeats = 0;
    do {
        sum = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t k = recent ? history - 1 : (i * 73u) & 127u;
            nvmtl_mm_entry *e =
#ifdef DEMAND
                nvmtl_mm_lookup(&s, requests[i & 127u]);
#else
                nvmtl_mm_by_mem(&s, requests[i & 127u]);
#endif
            if (!e || e->died || e->seq != k + 1) abort();
            sum += e->base;
        }
        repeats++;
        dt = ns() - start;
    } while ((recent || warm) && dt < 4000000 && repeats < 1024);
    /* Checksum is per identical batch, independent of the adaptive repeat count. */
    report(&s, name, repeats * n, dt, sum);
}
int main(void)
{
    churn("immediate_free", 0, 131072, 0);
    churn("immediate_literal", 0, 131072, 1);
    churn("fifo_4", 4, 131072, 0);
    churn("fifo_literal_4", 4, 131072, 1);
    churn("fifo_8", 8, 131072, 0);
    churn("fifo_9", 9, 131072, 0);
    churn("fifo_16", 16, 131072, 0);
    churn("fifo_literal_16", 16, 131072, 1);
    churn("fifo_literal_32", 32, 131072, 1);
    churn("fifo_64", 64, 131072, 0);
    churn("fifo_128", 128, 131072, 0);
    churn("fifo_256", 256, 131072, 0);
    churn("fifo_1024", 1024, 65536, 0);
    churn("fifo_4096", 4096, 32768, 0);
    lookup("latest", 4096, 2000000, 1, 0);
    lookup("old_heap_4k", 4096, 32768, 0, 0);
    lookup("old_heap_64k", 65536, 2048, 0, 0);
    lookup("old_heap_64k_warm", 65536, 2048, 0, 1);
    return 0;
}
