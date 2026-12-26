#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check the desktop GA106 / GA107 and six-core test matrix without a GPU.
Only read installer text. Run extracted arithmetic with synthetic OS, RAM and heap inputs.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def read(file):
    return (ROOT / file).read_text()


def function(source, signature):
    start = source.index(signature + "\n{") if signature + "\n{" in source else source.index(signature + " {")
    return source[start:source.index("\n}", start) + 2] + "\n"


ids = set(re.search(r'(?m)^SUPPORTED_IDS="([^"]+)"', read("package/install.sh"))[1].split())
desktop = {"2507", "2508", "2582", "2584"}
assert desktop <= ids, desktop - ids
arch = re.search(r'\{\s*(0x\w+),\s*(0x\w+),\s*7,\s*0x60,\s*"Ampere \(GA10x\)"',
                 read("plugin/nvmtl_dlss.c"))
assert arch and all(int(arch[1], 16) <= int(v, 16) <= int(arch[2], 16) for v in desktop)
assert 'case 0x170: gen = "Ampere"' in read("kexts/NVRM/NVRM.cpp")
device = read("plugin/NVMTLDevice.m")
vk = read("plugin/nvmtl_vk.c")
fb = read("kexts/NVRMFB/fb/nvrm-fb.cpp")
abi = read("kexts/NVRMFB/nvrm_vram_abi.h")
bar_default = re.search(r"(?m)^#define NVRM_VRAM_BAR1_BUDGET .*", abi)[0]
bar = fb[fb.index("static inline uint64_t nvrmVramBudget("):fb.index("\n}", fb.index(
    "static inline uint64_t nvrmSurfaceBudget(")) + 2]
width = function(device, "static NSInteger nvmtl_pipeline_compile_width(void)")
import_mb = re.search(r'"NVMTL_SURF_IMPORT_CACHE_MAX_MB", (.+?)\) << 20', device)[1]
source = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int64_t SInt64;
typedef long NSInteger;
static struct { struct { int activeProcessorCount; uint64_t physicalMemory; } processInfo; }
    NSProcessInfo = {{12, 0}};
static int nvmtl_sysctl_int(const char *name)
{
    if (!strcmp(name, "hw.nperflevels")) return 1;
    assert(!strcmp(name, "hw.physicalcpu"));
    return 6;
}
static uint64_t card_bytes, working_limit;
static uint64_t nvmtl_vk_vram_bytes(void) { return card_bytes; }
static uint64_t nvmtl_vk_working_set(void) { return working_limit; }
static void nvmtl_vk_vram_budget(uint64_t *b, uint64_t *u) { *b = card_bytes; *u = 0; }
static void nvlog(const char *fmt, ...) { (void)fmt; }
''' + bar_default + "\n" + bar + "\n" + width
source += function(vk, "static uint64_t nvmtl_vk_ws_reserve(void)")
source += function(vk, "uint64_t nvmtl_vk_recommended_working_set(void)")
source += "static unsigned import_limit_mb(void) { return " + import_mb + "; }\n"
source += r'''
int main(void)
{
    const uint64_t mib = 1ull << 20, gib = 1ull << 30;
    (void)gVramDisplayBytes;
    for (unsigned ram = 8; ram <= 32; ram += 2) {
        NSProcessInfo.processInfo.physicalMemory = ram * gib;
        assert(nvmtl_pipeline_compile_width() == (ram == 8 ? 4 : 5));
    }
    for (unsigned vram = 6; vram <= 8; vram += 2) {
        card_bytes = working_limit = vram * gib;
        const uint64_t cap = nvmtl_vk_recommended_working_set();
        assert(cap == card_bytes - card_bytes / 100 * 29);
        working_limit = 3 * gib;
        assert(nvmtl_vk_recommended_working_set() == working_limit);
        assert(import_limit_mb() == (vram == 6 ? 16 : 64));
        printf("VRAM %u GiB, recommendation ceiling %llu MiB, optional import limit %u MiB\n",
               vram, (unsigned long long)(cap / mib), import_limit_mb());
    }
    assert(nvrmSurfaceBudget(256 * mib, 0) == 192 * mib);
    assert(nvrmSurfaceBudget(256 * mib, 96 * mib) == 144 * mib);
    assert(nvrmSurfaceBudget(4 * gib, 96 * mib) == 2 * gib);
    assert(nvrmSurfaceBudget(8 * gib, 96 * mib) == 4 * gib);
    puts("PASS independent BAR sizes and display footprints, six physical cores with 8..32 GiB RAM");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    path = Path(d)
    (path / "policy.c").write_text(source)
    env = os.environ.copy()
    for key in ("NVMTL_PIPELINE_THREADS", "NVMTL_WS_RESERVE_MB"):
        env.pop(key, None)
    subprocess.run([env.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
                    "policy.c", "-o", "policy"], cwd=d, check=True)
    subprocess.run([path / "policy"], env=env, check=True, timeout=10)
print("PASS desktop IDs in installer text and GA10x range", *sorted(desktop))
