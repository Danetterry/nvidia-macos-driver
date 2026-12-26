#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compile the actual texture diagnostic and bounded mutex helper without Mach.
The pinned control uses immutable history so it can demonstrate the old read safely.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BASE = "9b26f2568be635f99f492371d9d409112d43a1a7"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--baseline", action="store_true")
args = parser.parse_args()


def read(name):
    if args.baseline:
        return subprocess.check_output(["git", "show", f"{BASE}:plugin/{name}"], cwd=ROOT, text=True)
    return (ROOT / "plugin" / name).read_text()


def extract(file, signature):
    src = read(file)
    a = src.index(signature)
    return src[a:src.index("\n}", a) + 2] + "\n"


program = r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <time.h>
#include "nvmtl_mem.h"
#include "nvmtl_nvk_layout.h"

static pthread_mutex_t g_mm_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_mm_state g_mm;
static int reads;
static void counted_describe(const nvmtl_mm_state *s, uint64_t addr, char *buf, size_t size)
{
    reads++;
    nvmtl_mm_describe(s, addr, buf, size);
}
#define nvmtl_mm_describe counted_describe
'''
program += extract("nvmtl_fault_context.h", "static inline int nvmtl_fx_lock_bounded(")
program += extract("nvmtl_vk.c", "static void nvmtl_fault_tic_line(")
program += r'''
static void *report(void *arg)
{
    uint32_t words[8] = { 0x10000 };
    nvmtl_fault_tic_line("view", words, 0x10000, arg, 700);
    return NULL;
}
int main(void)
{
    char line[700];
    pthread_t thread;
    assert(nvmtl_mm_add(&g_mm, &thread, 0x10000, 4096, 1, "tracked", 45));
    assert(!pthread_mutex_lock(&g_mm_lock));
    assert(!pthread_create(&thread, NULL, report, line));
    assert(!pthread_join(thread, NULL));
#ifdef BASELINE
    assert(reads == 1 && strstr(line, "tracked memory"));
#else
    assert(!reads && strstr(line, "memory history busy") && !strstr(line, "tracked memory"));
#endif
    printf("history reads after timeout = %d\n", reads);
    assert(!pthread_mutex_unlock(&g_mm_lock));
    reads = 0;
    report(line);
    assert(reads == 1 && strstr(line, "tracked memory") && !strstr(line, "memory history busy"));
    assert(!pthread_mutex_trylock(&g_mm_lock));
    assert(!pthread_mutex_unlock(&g_mm_lock));
    assert(!pthread_mutex_destroy(&g_mm_lock));
    free(g_mm.e);
    puts("PASS free lock yields full diagnostic and is released");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    p = Path(d)
    for name in ("nvmtl_mem.h", "nvmtl_nvk_layout.h"):
        (p / name).write_text(read(name))
    (p / "diagnostic.c").write_text(program)
    flags = ["-DBASELINE"] if args.baseline else []
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-pthread", "-O2", "-Wall",
                    "-Wextra", "-Werror", *flags, "diagnostic.c", "-o", "diagnostic"], cwd=d, check=True)
    subprocess.run([p / "diagnostic"], cwd=d, timeout=10, check=True)
