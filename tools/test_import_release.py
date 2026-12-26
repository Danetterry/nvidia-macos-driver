#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the real import-cache switch and release path with host-side fixtures."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BASE = "9b26f2568be635f99f492371d9d409112d43a1a7"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--baseline", action="store_true", help="test the pinned upstream release path")
parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
parser.add_argument("--sanitize", action="store_true")
args = parser.parse_args()


def read(name):
    if args.baseline:
        return subprocess.check_output(["git", "show", f"{BASE}:plugin/{name}"], cwd=ROOT, text=True)
    return (ROOT / "plugin" / name).read_text()


device = read("NVMTLDevice.m")
start = "static int nvmtl_ic_on(" if args.baseline else "static int g_ic_enabled;"
config = device[device.index(start):device.index("static uint64_t nvmtl_ic_idle_ns")]
put = device[device.index("static int nvmtl_ic_put("):device.index("static int nvmtl_surface_image_create(")]
get = device[device.index("static int nvmtl_ic_get("):device.index("static int nvmtl_ic_put(")]
assert device.count("nvmtl_ic_insert(") == 1
assert get.index("if (!nvmtl_ic_on() ||") < get.index("return nvmtl_vk_surface_vram(") < get.index("nvmtl_ic_insert(")
assert "if (!nvmtl_ic_put(&vb)) nvmtl_vk_buffer_destroy(&vb);" in device
assert "if (!nvmtl_ic_put(&_vramBuf)) nvmtl_vk_buffer_destroy(&_vramBuf);" in read("NVMTLObjects.m")

source = r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include "nvmtl_import_cache.h"
typedef struct { uintptr_t buf, tag; } nvk_buffer;
static nvmtl_ic g_ic;
static pthread_mutex_t g_ic_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned locks, clocks, destroys, held;
static atomic_int logs;
static void nvlog(const char *fmt, ...) { (void)fmt; atomic_fetch_add(&logs, 1); }
static void os_unfair_lock_lock(pthread_mutex_t *m)
{
    assert(!pthread_mutex_lock(m) && !held);
    held = 1; locks++;
}
static void os_unfair_lock_unlock(pthread_mutex_t *m)
{
    assert(held);
    held = 0;
    assert(!pthread_mutex_unlock(m));
}
#define CLOCK_UPTIME_RAW 7
static uint64_t clock_gettime_nsec_np(int kind)
{
    assert(kind == CLOCK_UPTIME_RAW && held);
    return ++clocks;
}
static void nvmtl_ic_destroy_all(unsigned char (*gone)[NVMTL_IC_PAYLOAD], int n)
{
    assert(n == 1 && !held);
    nvk_buffer b;
    memcpy(&b, gone[0], sizeof b);
    assert(b.buf == 123 && b.tag == 456);
    destroys++;
}
''' + config + put + r'''
#ifndef BASELINE
static void *first_use(void *p)
{
    assert(nvmtl_ic_on() == *(int *)p);
    return NULL;
}
#endif
int main(int argc, char **argv)
{
    assert(argc == 2);
    int enabled = atoi(argv[1]);
#ifndef BASELINE
    pthread_t threads[12];
    for (int i = 0; i < 12; i++) assert(!pthread_create(&threads[i], NULL, first_use, &enabled));
    for (int i = 0; i < 12; i++) assert(!pthread_join(threads[i], NULL));
#endif
    assert(nvmtl_ic_on() == enabled && atomic_load(&logs) == 1);
    assert(!setenv("NVMTL_SURF_IMPORT_CACHE", enabled ? "0" : "1", 1));
    assert(nvmtl_ic_on() == enabled);
    nvk_buffer a = {123, 456}, b = {0};
    for (int i = 0; i < 10000; i++) {
        assert(!nvmtl_ic_put(&a));
        assert(a.buf == 123 && a.tag == 456 && !destroys && !held);
    }
    printf("enabled=%d uncached_releases=10000 locks=%u clock_reads=%u\n", enabled, locks, clocks);
#ifdef BASELINE
    assert(locks == 10000 && clocks == locks);
#else
    assert(locks == (enabled ? 10000u : 0u) && clocks == locks);
#endif
    if (!enabled) return 0;
    unsigned char evicted[NVMTL_IC_PAYLOAD];
    uintptr_t old;
    assert(nvmtl_ic_insert(&g_ic, 7, 8192, 11, a.buf, &a, sizeof a, evicted, &old) && !old);
    assert(nvmtl_ic_acquire(&g_ic, 7, 8192, 11, &b, sizeof b));
    assert(nvmtl_ic_put(&a) && !a.buf && !a.tag && g_ic.s[0].refs == 1);
    assert(nvmtl_ic_put(&b) && !b.buf && !b.tag && !g_ic.s[0].refs && !destroys);
    assert(g_ic.s[0].idle_since == clocks);
    assert(nvmtl_ic_acquire(&g_ic, 7, 8192, 11, &a, sizeof a));
    assert(!nvmtl_ic_acquire(&g_ic, 7, 8192, 12, &b, sizeof b)); /* stale */
    assert(nvmtl_ic_put(&a) && !a.buf && !a.tag && !g_ic.s[0].id && destroys == 1);
    assert(!held && clocks == locks && locks == 10003);
    puts("PASS shared, idle, reacquired and stale release, one destruction outside the lock");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as folder:
    path = Path(folder)
    (path / "nvmtl_import_cache.h").write_text(read("nvmtl_import_cache.h"))
    (path / "release.c").write_text(source)
    flags = ["-DBASELINE"] if args.baseline else []
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    subprocess.run([args.cc, "-std=gnu11", "-O2", "-pthread", "-Wall", "-Wextra", "-Werror",
                    *flags, "release.c", "-o", "release"], cwd=path, check=True)
    for mode in (None, "0", "1"):
        env = os.environ.copy()
        env.pop("NVMTL_SURF_IMPORT_CACHE", None)
        if mode:
            env["NVMTL_SURF_IMPORT_CACHE"] = mode
        subprocess.run([path / "release", mode or "0"], env=env, timeout=20, check=True)
