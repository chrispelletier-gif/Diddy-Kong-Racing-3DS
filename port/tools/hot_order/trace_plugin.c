/*
 * QEMU plugin (qemu-arm, user mode): which blocks of code each thread of the ARM host build runs, for icache.c.
 *
 *   start=HEX   address of the function that marks a frame (hot_order.py gives render_scene's)
 *   skip=N      record from the Nth frame on
 *   count=N     for N frames
 *   dir=PATH    where to write blocks.txt ("id address instructions bytes") and t<thread>.bin (u32 ids in order)
 */
#include <glib.h>
#include <qemu-plugin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAX_THREADS 64
#define BUFFER_IDS (1 << 18)

static uint32_t *sIds[MAX_THREADS];
static unsigned sCount[MAX_THREADS];
static FILE *sFiles[MAX_THREADS];
static FILE *sBlocks;
static GMutex sLock;
static unsigned sNextId;
static uint64_t sStart;
static long sSkip, sFrames, sSeen;
static volatile int sOn;
static char sDir[256] = ".";

static void on_block(unsigned int cpu, void *id) {
    if (!sOn || cpu >= MAX_THREADS) {
        return;
    }
    if (sIds[cpu] == NULL) {
        char path[300];
        snprintf(path, sizeof(path), "%s/t%u.bin", sDir, cpu);
        sIds[cpu] = malloc(BUFFER_IDS * sizeof(uint32_t));
        sFiles[cpu] = fopen(path, "wb");
    }
    sIds[cpu][sCount[cpu]++] = (uint32_t) (uintptr_t) id;
    if (sCount[cpu] == BUFFER_IDS) {
        fwrite(sIds[cpu], sizeof(uint32_t), BUFFER_IDS, sFiles[cpu]);
        sCount[cpu] = 0;
    }
}

static void on_frame(unsigned int cpu, void *unused) {
    long seen = __sync_add_and_fetch(&sSeen, 1);
    if (seen == sSkip) {
        sOn = 1;
    }
    if (seen == sSkip + sFrames) {
        sOn = 0;
    }
}

static void on_translate(qemu_plugin_id_t plugin, struct qemu_plugin_tb *tb) {
    size_t n = qemu_plugin_tb_n_insns(tb);
    struct qemu_plugin_insn *last = qemu_plugin_tb_get_insn(tb, n - 1);
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    uint64_t end = qemu_plugin_insn_vaddr(last) + qemu_plugin_insn_size(last);
    unsigned id;
    g_mutex_lock(&sLock);
    id = sNextId++;
    fprintf(sBlocks, "%u %lx %zu %lu\n", id, (unsigned long) start, n, (unsigned long) (end - start));
    g_mutex_unlock(&sLock);
    if (start == sStart) {
        qemu_plugin_register_vcpu_tb_exec_cb(tb, on_frame, QEMU_PLUGIN_CB_NO_REGS, NULL);
    }
    qemu_plugin_register_vcpu_tb_exec_cb(tb, on_block, QEMU_PLUGIN_CB_NO_REGS, (void *) (uintptr_t) id);
}

static void on_end(qemu_plugin_id_t plugin, void *unused) {
    int i;
    sOn = 0;
    for (i = 0; i < MAX_THREADS; i++) {
        if (sFiles[i] != NULL) {
            fwrite(sIds[i], sizeof(uint32_t), sCount[i], sFiles[i]);
            fclose(sFiles[i]);
        }
    }
    fclose(sBlocks);
    fprintf(stderr, "trace: %ld frames seen\n", sSeen);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t plugin, const qemu_info_t *info, int argc, char **argv) {
    char path[300];
    int i;
    for (i = 0; i < argc; i++) {
        if (strncmp(argv[i], "start=", 6) == 0) {
            sStart = strtoull(argv[i] + 6, NULL, 16);
        } else if (strncmp(argv[i], "skip=", 5) == 0) {
            sSkip = atol(argv[i] + 5);
        } else if (strncmp(argv[i], "count=", 6) == 0) {
            sFrames = atol(argv[i] + 6);
        } else if (strncmp(argv[i], "dir=", 4) == 0) {
            snprintf(sDir, sizeof(sDir), "%s", argv[i] + 4);
        }
    }
    snprintf(path, sizeof(path), "%s/blocks.txt", sDir);
    sBlocks = fopen(path, "w");
    if (sBlocks == NULL) {
        return -1;
    }
    qemu_plugin_register_vcpu_tb_trans_cb(plugin, on_translate);
    qemu_plugin_register_atexit_cb(plugin, on_end, NULL);
    return 0;
}
