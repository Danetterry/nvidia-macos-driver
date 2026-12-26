/* SPDX-License-Identifier: GPL-3.0-only
   cc -std=c11 -O2 -I plugin tools/test_memory_index.c -o /tmp/test_memory_index && /tmp/test_memory_index
   Exercise the production header, including both independent allocation failures. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned deny_index, deny_growth, deny_history, index_calls;
static void *index_alloc(size_t n, size_t size)
{
    index_calls++;
    return deny_index || (deny_growth && n > 256) ? NULL : calloc(n, size);
}
static void *history_alloc(void *p, size_t size)
{
    return deny_history ? NULL : realloc(p, size);
}
#define calloc index_alloc
#define realloc history_alloc
#include "nvmtl_mem.h"
#undef realloc
#undef calloc

static const void *handle(uint32_t id) { return (const void *)((uintptr_t)id << 8); }
static void clear_state(nvmtl_mm_state *s)
{
    free(s->e);
    free(s->by_mem);
    memset(s, 0, sizeof *s);
}
static void add(nvmtl_mm_state *s, uint32_t id)
{
    const uint32_t seq = s->n + 1;
    assert(nvmtl_mm_add(s, handle(id), (uint64_t)seq << 16, 4096, 2, "pool", seq) == seq);
}
static void boundaries(void)
{
    for (unsigned n = 0; n <= 80; n++) {
        nvmtl_mm_state s = {0};
        for (unsigned i = 1; i <= n; i++) add(&s, i);
        for (unsigned i = n; i; i--) {
            assert(nvmtl_mm_lookup(&s, handle(i)) == &s.e[i - 1]);
            assert((s.by_mem != NULL) == (n - i >= 24));
        }
        assert(!nvmtl_mm_lookup(&s, handle(n + 1)));
        assert(!nvmtl_mm_lookup(&s, NULL));
        clear_state(&s);
    }
    index_calls = 0;
    puts("PASS all positions, misses and group boundaries for lengths 0 through 80");
}
static void labels_and_activation(void)
{
    nvmtl_mm_state s = {0};
    const char *labels[] = { NULL, "", "?", "vkAllocateMemory", "01234567890123456789012345678901234567",
        "012345678901234567890123456789012345678", "0123456789012345678901234567890123456789",
        "01234567890123456789012345678901234567890123456789" };
    for (unsigned i = 0; i < 8; i++) {
        char expected[40];
        const char *k = labels[i] ? labels[i] : "?";
        snprintf(expected, sizeof expected, "%s", k);
        assert(nvmtl_mm_add(&s, handle(i + 1), 0, 1, 0, labels[i], 1));
        assert(!strcmp(s.e[i].kind, expected));
    }
    for (unsigned i = 1; i <= 512; i++) {
        nvmtl_mm_died(&s, handle(i), 2);
        add(&s, i + 8);
    }
    assert(s.live == 8 && !s.indexed && !s.by_mem && !index_calls);
    assert(nvmtl_mm_by_mem(&s, handle(1)) == s.e && s.e->died == 2);
    assert(!index_calls);  /* Reading for diagnostics does not allocate. */
    add(&s, 521);
    assert(nvmtl_mm_lookup(&s, handle(498)) == &s.e[497] && !index_calls);
    assert(nvmtl_mm_lookup(&s, handle(497)) == &s.e[496]);
    assert(s.by_mem && s.indexed == 512 && s.live == 9);
    assert(nvmtl_mm_by_mem(&s, handle(520)) == &s.e[519]);
    nvmtl_mm_died(&s, handle(521), 3);
    nvmtl_mm_died(&s, handle(520), 4);
    add(&s, 1);
    assert(s.indexed == 512 && s.live == 8);
    add(&s, 2);
    assert(nvmtl_mm_by_mem(&s, handle(1)) == &s.e[521]);
    clear_state(&s);
    index_calls = 0;
    puts("PASS label truncation, short histories, incremental activation and reuse");
}
static void failures(void)
{
    nvmtl_mm_state s = {0};
    assert(!nvmtl_mm_add(&s, NULL, 0, 0, 0, NULL, 1));
    assert(!nvmtl_mm_by_mem(&s, NULL));
    deny_history = 1;
    assert(!nvmtl_mm_add(&s, handle(1), 1, 1, 0, NULL, 1) && !s.n && !s.by_mem);
    deny_history = 0;
    deny_index = 1;
    for (unsigned i = 1; i <= 128; i++) add(&s, i);
    assert(!nvmtl_mm_lookup(&s, NULL) && !index_calls);
    assert(nvmtl_mm_lookup(&s, handle(1)) == s.e && !nvmtl_mm_lookup(&s, handle(129)));
    assert(index_calls == 1 && !s.by_mem && !s.indexed);
    deny_index = 0; deny_growth = 1;
    for (unsigned i = 129; i <= 255; i++) add(&s, i);
    assert(nvmtl_mm_lookup(&s, handle(1)) == s.e && index_calls == 1);
    add(&s, 256);
    assert(nvmtl_mm_lookup(&s, handle(192)) == &s.e[191]);
    const unsigned attempts = index_calls;
    assert(attempts == 3 && s.indexed == 192 && s.by_mem_used == 192);
    nvmtl_mm_died(&s, handle(1), 700);
    add(&s, 1); add(&s, 4);
    assert(nvmtl_mm_by_mem(&s, handle(1)) == &s.e[256]);
    nvmtl_mm_died(&s, handle(1), 0);
    nvmtl_mm_died(&s, handle(1), 900);
    assert(s.e[0].died == 700 && s.e[256].died == 1 && s.live == s.n - 2);
    assert(nvmtl_mm_at(&s, UINT64_C(65536)) == s.e);
    for (unsigned i = 259; i <= 383; i++) add(&s, i);
    assert(nvmtl_mm_lookup(&s, handle(1)) == &s.e[256] && index_calls == attempts);
    deny_growth = 0;
    add(&s, 384);
    assert(nvmtl_mm_lookup(&s, handle(1)) == &s.e[256] && s.indexed == 384);
    for (unsigned i = 385; i <= 1024; i++) add(&s, i);
    assert(nvmtl_mm_lookup(&s, handle(1)) == &s.e[256] && s.indexed == 896);
    assert(nvmtl_mm_lookup(&s, handle(1)) == &s.e[256]);
    assert(s.indexed == s.n && s.n == s.cap);
    deny_history = 1;
    assert(!nvmtl_mm_add(&s, handle(1), 0, 0, 0, NULL, 0));
    assert(s.n == 1024 && s.live == 1022 && s.indexed == s.n && !s.unbased);
    assert(nvmtl_mm_by_mem(&s, handle(1)) == &s.e[256]);
    deny_history = 0;
    add(&s, 1);
    assert(nvmtl_mm_by_mem(&s, handle(1)) == &s.e[1024]);
    clear_state(&s);
    s.n = s.cap = UINT32_C(1) << 31;
    assert(!nvmtl_mm_add(&s, handle(1), 0, 1, 2, "overflow", 1));
    puts("PASS initial failure, failed growth, retries, pending reuse, history failure and overflow");
}

static void collisions(void)
{
    nvmtl_mm_state s = {0};
    uint32_t ids[96], n = 0;
    /* Cluster right at the end to force wraparound in a 256-slot table. */
    for (uint32_t i = 1; n < 96; i++)
        if ((nvmtl_mm_hash(handle(i)) & 255) == 255) ids[n++] = i;
    for (uint32_t i = 0; i < n; i++) add(&s, ids[i]);
    for (uint32_t i = 0; i < n; i++) assert(nvmtl_mm_lookup(&s, handle(ids[i])) == &s.e[i]);
    for (uint32_t i = 0; i < n; i++) add(&s, ids[i]);
    assert(s.by_mem_used == n);
    for (uint32_t i = 0; i < n; i++) assert(nvmtl_mm_lookup(&s, handle(ids[i])) == &s.e[n + i]);
    clear_state(&s);
    puts("PASS 96 colliding keys, wraparound and replacement");
}

static void replay(void)
{
    enum { KEYS = 8192, STEPS = 100000 };
    static uint32_t latest[KEYS + 1];
    static uint64_t death[STEPS + 1];
    nvmtl_mm_state s = {0};
    uint32_t rng = 12345, expected_n = 0, expected_live = 0;
    for (unsigned i = 1; i <= STEPS; i++) {
        rng = 1664525u * rng + 1013904223u;
        const unsigned id = 1 + ((rng >> 7) % KEYS);
        const void *mem = handle(id);
        const uint32_t old = latest[id];
        if ((rng & 3) < 2) {
            add(&s, id);
            latest[id] = ++expected_n;
            expected_live++;
        } else if (rng & 1) {
            nvmtl_mm_died(&s, mem, i);
            if (old && !death[old]) { expected_live--; death[old] = i; }
        }
        assert(s.live == expected_live && s.n == expected_n);
        const nvmtl_mm_entry *e = nvmtl_mm_by_mem(&s, mem);
        assert(e == nvmtl_mm_lookup(&s, mem));
        assert(e == (latest[id] ? &s.e[latest[id] - 1] : NULL));
        assert(!e || (e->seq == latest[id] && e->died == death[latest[id]]));
    }
    for (unsigned i = 0; i < expected_n; i++)
        assert(s.e[i].seq == i + 1 && s.e[i].died == death[i + 1]);
    assert(!nvmtl_mm_lookup(&s, handle(KEYS + 1)));
    assert(s.indexed == s.n && s.by_mem_used <= KEYS);
    clear_state(&s);
    puts("PASS 100000 deterministic add, free and lookup operations with an independent oracle");
}
int main(void)
{
    boundaries(); labels_and_activation(); failures(); collisions(); replay();
    return 0;
}
