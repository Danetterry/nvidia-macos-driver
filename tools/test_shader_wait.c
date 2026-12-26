/* SPDX-License-Identifier: GPL-3.0-only
   cc -std=gnu11 -O2 -pthread -I plugin tools/test_shader_wait.c -o /tmp/test_shader_wait && /tmp/test_shader_wait
   The same real pthread waits run against the pinned header with -DMEASURE_BASELINE. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { WORKERS = 5, OTHER = 64 };
static const char *const keys[] = { "fragment", "vertex", "kernel", "unrelated" };
static const int groups[WORKERS] = { 0, 0, 1, 1, 2 };
static int objects[4];
static _Thread_local int worker = -1;
static pthread_cond_t *waiting[WORKERS];
static int publishing, broadcasts, unrelated, intended, inits, destroys;
static int reject_cv, reject_alloc, reject_key, retains, releases;

/* The flight mutex serializes observations, including wait entry and return. Count
   targeted waiters, independent of spurious wakeups and actual CPU scheduling. */
static int watched_wait(pthread_cond_t *cv, pthread_mutex_t *mu)
{
    assert(worker >= 0 && worker < WORKERS);
    waiting[worker] = cv;
    int rc = pthread_cond_wait(cv, mu);
    waiting[worker] = NULL;
    return rc;
}
static int watched_broadcast(pthread_cond_t *cv)
{
    broadcasts++;
    for (int i = 0; i < WORKERS; i++)
        if (waiting[i] == cv) {
            if (groups[i] == publishing) intended++;
            else unrelated++;
        }
    return pthread_cond_broadcast(cv);
}
static int watched_init(pthread_cond_t *cv, const pthread_condattr_t *attr)
{
    if (reject_cv) return EAGAIN;
    inits++;
    return pthread_cond_init(cv, attr);
}
#ifndef MEASURE_BASELINE
static int watched_destroy(pthread_cond_t *cv) { destroys++; return pthread_cond_destroy(cv); }
#define pthread_cond_destroy watched_destroy
#endif
static void *watched_alloc(size_t n, size_t w) { return reject_alloc ? NULL : calloc(n, w); }
static char *watched_key(const char *p) { return reject_key ? NULL : strdup(p); }
#define pthread_cond_wait watched_wait
#define pthread_cond_broadcast watched_broadcast
#define pthread_cond_init watched_init
#define calloc watched_alloc
#define strdup watched_key
#include "nvmtl_pretranslate.h"
#undef pthread_cond_wait
#undef pthread_cond_broadcast
#undef pthread_cond_init
#undef pthread_cond_destroy
#undef calloc
#undef strdup

static nvmtl_sf sf;
static void *retain(void *obj) { retains++; return obj; }
static void release(void *obj) { assert(obj); releases++; }
static void *expected(int k) { return k == 1 ? NULL : &objects[k]; }
static void *request(void *arg)
{
    worker = (int)(intptr_t)arg;
    const int k = groups[worker];
    void *got = &objects[3];
    assert(!nvmtl_sf_begin(&sf, keys[k], 1, &got) && got == expected(k));
    return got;
}
static void wait_for(int n)
{
    for (;;) {
        int count = 0;
        pthread_mutex_lock(&sf.mu);
        for (int i = 0; i < WORKERS; i++) count += waiting[i] != NULL;
        pthread_mutex_unlock(&sf.mu);
        if (count == n) return;
        sched_yield();
    }
}
static void close_flight(void)
{
    assert(!sf.head && !pthread_cond_destroy(&sf.cv) && !pthread_mutex_destroy(&sf.mu));
}
static void exercise(int fallback)
{
    broadcasts = unrelated = intended = inits = destroys = retains = releases = 0;
    nvmtl_sf_init(&sf, retain, release);
    pthread_t workers[WORKERS];
    for (int k = 0; k < 3; k++) assert(nvmtl_sf_begin(&sf, keys[k], 1, NULL));
    for (int i = 0; i < WORKERS; i++) {
        /* Only the first waiter's init fails. Subsequent waiters for the same
           key must join its fallback even when initialization can succeed. */
        reject_cv = fallback && i == 0;
        assert(!pthread_create(&workers[i], NULL, request, (void *)(intptr_t)i));
        wait_for(i + 1);
    }
    reject_cv = 0;
    void *got = &objects[3];
    assert(!nvmtl_sf_begin(&sf, keys[0], 0, &got) && !got);
    publishing = 3;
    for (int i = 0; i < OTHER; i++) {
        assert(nvmtl_sf_begin(&sf, keys[3], 1, NULL));
        nvmtl_sf_publish(&sf, keys[3], expected(3));
        nvmtl_sf_retire(&sf, keys[3]);
    }
    int extra = unrelated;
    for (int k = 0; k < 3; k++) {
        publishing = k;
        nvmtl_sf_publish(&sf, keys[k], expected(k));
        got = &objects[3];
        assert(!nvmtl_sf_begin(&sf, keys[k], 1, &got) && got == expected(k));
        nvmtl_sf_retire(&sf, keys[k]);
        /* Reuse the key before joining its original waiters. */
        assert(nvmtl_sf_begin(&sf, keys[k], 1, NULL));
        nvmtl_sf_publish(&sf, keys[k], expected(3));
        nvmtl_sf_retire(&sf, keys[k]);
        for (int i = 0; i < WORKERS; i++) if (groups[i] == k) {
            void *value;
            assert(!pthread_join(workers[i], &value) && value == expected(k));
        }
    }
    assert(retains == releases + 5);  /* Three successful waiters plus two late readers. */
    printf("waiters=%d other_publications=%d unrelated_targets_during_other=%d broadcasts=%d fallback=%d\n",
           WORKERS, OTHER, extra, broadcasts, fallback);
#ifdef MEASURE_BASELINE
    assert(extra == WORKERS * OTHER && broadcasts == OTHER + 6);
#else
    assert(!extra && !unrelated && intended == WORKERS && broadcasts == 3);
    assert(inits == 4 - fallback && destroys == inits - 1);
#endif
    close_flight();
}
int main(void)
{
    alarm(20);
    exercise(0);
#ifndef MEASURE_BASELINE
    exercise(1);
    nvmtl_sf_init(&sf, NULL, NULL);
    void *result = &objects[0];
    reject_alloc = 1;
    assert(!nvmtl_sf_begin(&sf, "oom", 1, &result) && !result && !sf.head);
    reject_alloc = 0; reject_key = 1; result = &objects[0];
    assert(!nvmtl_sf_begin(&sf, "oom", 1, &result) && !result && !sf.head);
    reject_key = 0;
    assert(nvmtl_sf_begin(&sf, "oom", 1, &result));
    nvmtl_sf_publish(&sf, "oom", NULL);
    nvmtl_sf_retire(&sf, "oom");
    close_flight();
#endif
    alarm(0);
    return 0;
}
