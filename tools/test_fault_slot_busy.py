#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Check the lock scopes of the optional slot report without loading a driver.

Use the actual guarded source regions and immutable test data. The observations
are access counts only; this test never changes a shared table concurrently.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "plugin/nvmtl_vk.c").read_text()
body = source.split("static void nvmtl_fault_slot_report(uint64_t ptr, FILE *f)\n{", 1)[1].split("\n}", 1)[0]
live = body[body.index("    if (!nvmtl_loss_mutex_lock(&g_lv_lock"):body.index("    if (!ec.map")]
slot = body[body.index("    if (!nvmtl_loss_mutex_lock(&g_sl_lock"):body.index("    // Both the history")]
revisit = body[body.rindex("            if (!nvmtl_loss_mutex_lock(&g_sl_lock"):body.index("\n        }\n    } else {", body.rindex("            if (!nvmtl_loss_mutex_lock(&g_sl_lock"))]
assert body.count("seen[nseen++] = slot") == 1 and "seen[nseen++] = slot" in slot

program = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef struct { int map; } nvmtl_lv_entry;
static nvmtl_lv_entry known = {1};
static int g_lv_lock, g_sl_lock, g_lv, g_im, g_vw;
static int lv_allowed, sl_allowed, reads, releases, accesses, histories, busy_returns;
static unsigned seen[64], nseen;
static int nvmtl_loss_mutex_lock(int *m, const char *unused) {
    (void)unused;
    if (!(m == &g_lv_lock ? lv_allowed : sl_allowed)) { busy_returns++; return 0; }
    assert(!*m); *m = 1; return 1;
}
static void pthread_mutex_unlock(int *m) { assert(*m); *m = 0; releases++; }
static const nvmtl_lv_entry *nvmtl_lv_find(int *table, uint64_t p) {
    assert(table == &g_lv && p == 7 && g_lv_lock); reads++; return &known;
}
static void history(void) { assert(g_sl_lock); histories++; }
#define nvmtl_vw_index_history(a,b,c,d,e,f) history()
static void snapshot(uint64_t ptr, uint32_t slot) {
""" + live + "    assert(ec.map);\n" + slot + r"""
    assert(g_sl_lock); accesses++; pthread_mutex_unlock(&g_sl_lock);
}
static void again(unsigned ti, unsigned si) {
""" + revisit + r"""
}
int main(void) {
    (void)g_vw; (void)g_im;
    snapshot(7, 4);
    assert(busy_returns == 1 && !reads && !releases && !nseen);
    lv_allowed = 1;
    snapshot(7, 4);
    assert(busy_returns == 2 && reads == 1 && releases == 1 && !accesses && !nseen);
    again(5, 6);
    assert(busy_returns == 3 && !histories && releases == 1);
    sl_allowed = 1;
    snapshot(7, 4);
    assert(reads == 2 && accesses == 1 && nseen == 1 && seen[0] == 4 && releases == 3);
    again(5,6);
    again(5,5);
    assert(histories == 3 && releases == 5 && !g_lv_lock && !g_sl_lock);
    puts("PASS: three busy lock paths skipped, retry and healthy history preserved");
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    (d / "guards.c").write_text(program)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                    str(d / "guards.c"), "-o", str(d / "guards")], check=True)
    subprocess.run([str(d / "guards")], check=True, timeout=10)
