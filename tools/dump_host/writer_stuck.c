/* The hang writer with a stuck GPU, on the host (tools/test_dump_parts.py runs it). The same calls as the PM64 hang path
 * (3ds/src/pm_hangdump.c pm_hangdump_write): set_gpu, set_gpu_stuck(1), run with a provider that dumps three regions and
 * the state file. The queue has 3 entries not yet completed (curEntry 7, lastEntry 4); entry 4 is a command list.
 * The step lines go to stdout in order. Prints "run <ok> gsp <offset>" at the end.
 *
 * SPDX-License-Identifier: MIT
 * Copyright (c) the ctr-devkit authors
 */
#include <stdio.h>
#include <string.h>

#include <3ds.h>
#include "ctrdk/dump.h"

u32 stub_gsp_last_offset(void);

/* The buffers are static and the binary is linked -no-pie: the queue holds the list address in a 32-bit word (as on the 3DS),
 * so the address must fit 32 bits. */
static u32 list_words[16]; /* the command list of entry 4: 64 bytes */
static u32 region_vmain[256];
static u32 region_idx[128];
static u32 region_mask[64];
static gxCmdEntry_s entries[256];
static gxCmdQueue_s queue;
static uint8_t scratch[4096];

static void provider(void* user) {
    (void)user;
    ctrdk_dump_region("vmain", region_vmain, sizeof region_vmain);
    ctrdk_dump_region("idx", region_idx, sizeof region_idx);
    ctrdk_dump_region("mask_lin", region_mask, sizeof region_mask);
    ctrdk_dump_file("state.txt", "phase test\nbuild test\n", 22);
}

static void log_line(const char* text, void* user) {
    (void)user;
    printf("%s\n", text);
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    for (unsigned i = 0; i < sizeof list_words / sizeof list_words[0]; i++) list_words[i] = 0xC0DE0000u | i;
    memset(entries, 0, sizeof entries);
    entries[4].data[0] = 0x01u; /* a command list (id 01) */
    entries[4].data[1] = (u32)(uintptr_t)list_words;
    entries[4].data[2] = sizeof list_words;
    entries[5].data[0] = 0x04u; /* any other entry */
    entries[6].data[0] = 0x04u;
    queue.numEntries = 7;
    queue.maxEntries = 256;
    queue.curEntry = 7;
    queue.lastEntry = 4;
    queue.entries = entries;

    ctrdk_dump_set_log(log_line, NULL);
    ctrdk_dump_add_provider(provider, NULL);
    ctrdk_dump_set_gpu(&queue, scratch, sizeof scratch);
    ctrdk_dump_set_gpu_stuck(1);
    int ok = ctrdk_dump_run(argv[1], NULL);
    printf("run %d gsp %08lx\n", ok, (unsigned long)stub_gsp_last_offset());
    fflush(stdout);
    return 0;
}
