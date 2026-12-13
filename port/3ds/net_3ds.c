/* The network for bug reports (bugreport_3ds.c) and updates (update_3ds.c). */
#include <3ds.h>
#include <curl/curl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "net_3ds.h"
#include "github_ca.h"
#include "plat/plat.h"
#include "plat/heap_probe.h"
#include "plat/net_arena.h"

#define CA_FILE_PATH "sdmc:/3ds/dkr/cacert.pem"

static LightLock sLock = 1; // Unlocked (LightLock_Init) before anything runs.
static int sUsers;
static u32 *sSocBuffer;
static u32 sSocSize;
static void arena_reserve(void);

// The lowest priority a game thread gets is 0x3F (plat_3ds.c, which only the idle meter uses); this is just above.
#define BACKGROUND_PRIO 0x3E
static __thread s32 sSavedPrio = -1;
static __thread s32 sHeldPrio = -1; // DKR_NET_PRIO_OLD: the priority before the held transfer lowered it

void net_3ds_background(int background) {
    s32 prio = 0;

    if (plat_old_3ds()) {
        // Below the game on an Old 3DS, whose game core is busy all race (and on the overworld), the report or
        // upload never ran: the bug report shortcut did nothing at all. It keeps its priority until the transfer
        // holds the game (net_3ds_begin, DKR_NET_PRIO_OLD).
        return;
    }
    if (background && sSavedPrio < 0) {
        if (R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)) && prio < BACKGROUND_PRIO) {
            sSavedPrio = prio;
            svcSetThreadPriority(CUR_THREAD_HANDLE, BACKGROUND_PRIO);
        }
    } else if (!background && sSavedPrio >= 0) {
        svcSetThreadPriority(CUR_THREAD_HANDLE, sSavedPrio);
        sSavedPrio = -1;
    }
}

/*
 * DKR_NET_PRIO_OLD (default 0x30 on an Old 3DS; 0 keeps the caller's priority, as before): once the game is held for
 * the transfer (DKR_NET_HOLD), the sender drops from 0x18 to this, below the game's threads (0x19-0x2F) and above the
 * idle meters. The send, run at 0x18 on the game's core, kept the GSP event thread and the watchdog (both 0x18 there
 * on an Old 3DS) from running while it compressed and encrypted: the 3DS kernel does not share time between equal
 * priorities. A lost GPU event leaves the renderer waiting for good, with no watchdog to say so (the Bench 6 freeze,
 * 2026-11-28). Held, the game is idle, so the send still gets the core. Only while held: before that the game is
 * running, and below it the report would never be made.
 */
static void held_priority(int lower) {
    s32 prio = 0;
    if (lower && sHeldPrio < 0) {
        int want = plat_switch("DKR_NET_PRIO_OLD", 0x30);
        if (want >= 0x19 && want <= 0x3F && R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)) &&
            prio < want) {
            sHeldPrio = prio;
            svcSetThreadPriority(CUR_THREAD_HANDLE, want);
            plat_log("network: sender at 0x%02X (was 0x%02lX)", want, (long) prio);
        }
    } else if (!lower && sHeldPrio >= 0) {
        svcSetThreadPriority(CUR_THREAD_HANDLE, sHeldPrio);
        sHeldPrio = -1;
    }
}

/*
 * DKR_NET_SOC_KEEP (default 1): the socket service's buffer is made once and kept, instead of a new one (1 MB, or
 * less if that does not fit) taken from the heap the game also uses on every send and freed after it. On an Old 3DS
 * after a bench that heap is nearly full, and each send cut it into smaller pieces: the third to fifth sends of one
 * night made their issue and then had no room for the attachments (2026-11-28). socInit and socExit still run per
 * send. net_3ds_reserve takes it at start-up on an Old 3DS (512 KB), before the game has filled the heap.
 */
static int soc_keep(void) {
    return plat_switch("DKR_NET_SOC_KEEP", 1) != 0;
}

void net_3ds_reserve(void) {
    arena_reserve(); // DKR_NET_ARENA_KB, before the socket buffer
    LightLock_Lock(&sLock);
    if (sSocBuffer == NULL && plat_old_3ds() && soc_keep()) {
        sSocBuffer = memalign(0x1000, 0x80000);
        plat_heap_name(sSocBuffer, "socket buffer");
        sSocSize = sSocBuffer != NULL ? 0x80000 : 0;
        plat_log("network: socket buffer %lu KB kept from start-up%s", (unsigned long) (sSocSize / 1024),
                 sSocBuffer != NULL ? "" : " (did not fit)");
    }
    LightLock_Unlock(&sLock);
}

unsigned long net_3ds_buffer_kb(void) {
    return (unsigned long) (sSocSize / 1024);
}

/*
 * DKR_NET_MEMLOG (default 1): libcurl's memory goes through these (curl_global_init_mem), which count what it holds
 * and, the moment one of its allocations fails, keep the size it asked for and the heap right then. Bench 30 (#688,
 * 35 races) lost its big files with libcurl saying "Out of memory" or "Failed sending HTTP POST request" on every try
 * of a file's first 57 KB part while the heap had 1.5 MB free in one block between tries, and every comment of 20 KB
 * or less went; send_errors.txt then says what libcurl could not get (net_3ds_mem_text).
 */
extern u32 __ctru_heap_size;
static volatile unsigned long sCurlHeld, sCurlPeak, sCurlFailed, sCurlFailFree, sCurlFailLargest, sCurlFailCount;

static unsigned long heap_free_kb_now(void) {
    struct mallinfo info = mallinfo();
    return (unsigned long) ((info.fordblks + (__ctru_heap_size - info.arena)) / 1024);
}

static unsigned long largest_kb_now(void) {
    return heap_probe_largest_kb(heap_free_kb_now()); // heap_probe.h: really tries (the old loop was compiled away)
}

/*
 * DKR_NET_ARENA_KB (default 320 on an Old 3DS, 0 = off, the old way; New 3DS 0): libcurl's memory comes from one
 * block taken at start-up (net_3ds_reserve), before the game has cut the C heap into small pieces (net_arena.h).
 * libcurl asks for 64 KB at once (its upload buffer; its request buffer grows by doubling) on every request, and after
 * a bench the Old 3DS heap has no free piece that big however much is free in total: every failed send since
 * 2026-12-01 failed there (send_errors.txt: "the first 65536 bytes"). What does not fit in the arena still comes from
 * malloc, counted (net_3ds_mem_text). bugreport.c's resend list (about 44 KB) comes from it too. libcurl alone used
 * up to 99 KB plus the 64 KB it could not get (send_errors.txt, run 101); 320 KB leaves room for both and for gaps. sArenaOff: Test run > Broken heap send test's control send, the arena unused.
 */
static LightLock sArenaLock = 1;
static int sArenaOn;
static volatile int sArenaOff;
static unsigned long sArenaFallbacks;

static void *arena_take(size_t size) {
    void *p = NULL;
    if (sArenaOn && !sArenaOff) {
        LightLock_Lock(&sArenaLock);
        p = net_arena_alloc(size);
        LightLock_Unlock(&sArenaLock);
        if (p == NULL) {
            sArenaFallbacks++;
        }
    }
    return p;
}

static int arena_owns(const void *p) {
    return sArenaOn && net_arena_owns(p);
}

static size_t usable(const void *p) {
    return arena_owns(p) ? net_arena_usable(p) : malloc_usable_size((void *) p);
}

static void curl_counted(void *p, size_t size, int add) {
    if (p == NULL) {
        if (add && size > 0) {
            sCurlFailCount++;
            if (sCurlFailed == 0) {
                sCurlFailed = (unsigned long) size;
                sCurlFailFree = heap_free_kb_now();
                sCurlFailLargest = largest_kb_now();
            }
        }
        return;
    }
    if (add) {
        sCurlHeld += usable(p);
        if (sCurlHeld > sCurlPeak) {
            sCurlPeak = sCurlHeld;
        }
    } else {
        sCurlHeld -= usable(p);
    }
}

static void *curl_mem_malloc(size_t size) {
    void *p = arena_take(size);
    if (p == NULL) {
        p = malloc(size);
    }
    curl_counted(p, size, 1);
    return p;
}

static void curl_mem_free(void *p) {
    if (p != NULL) {
        curl_counted(p, 0, 0);
        if (arena_owns(p)) {
            LightLock_Lock(&sArenaLock);
            net_arena_free(p);
            LightLock_Unlock(&sArenaLock);
        } else {
            free(p);
        }
    }
}

static void *curl_mem_realloc(void *old, size_t size) {
    size_t had;
    void *p;
    if (old == NULL) {
        return curl_mem_malloc(size);
    }
    if (size == 0) {
        curl_mem_free(old);
        return NULL;
    }
    had = usable(old);
    if (arena_owns(old)) {
        LightLock_Lock(&sArenaLock);
        p = net_arena_realloc(old, size);
        LightLock_Unlock(&sArenaLock);
        if (p == NULL) { // Too big for the arena now: to malloc
            sArenaFallbacks++;
            p = malloc(size);
            if (p != NULL) {
                memcpy(p, old, had < size ? had : size);
                LightLock_Lock(&sArenaLock);
                net_arena_free(old);
                LightLock_Unlock(&sArenaLock);
            }
        }
    } else {
        p = realloc(old, size);
        if (p == NULL && (p = arena_take(size)) != NULL) { // The heap has no piece that big: to the arena
            memcpy(p, old, had < size ? had : size);
            free(old);
        }
    }
    if (p != NULL) {
        sCurlHeld -= had;
        curl_counted(p, size, 1);
    } else {
        curl_counted(NULL, size, 1);
    }
    return p;
}

static char *curl_mem_strdup(const char *text) {
    size_t n = strlen(text) + 1;
    char *p = curl_mem_malloc(n);
    if (p != NULL) {
        memcpy(p, text, n);
    }
    return p;
}

static void *curl_mem_calloc(size_t count, size_t size) {
    void *p;
    if (size != 0 && count > (size_t) -1 / size) {
        curl_counted(NULL, (size_t) -1, 1);
        return NULL;
    }
    p = curl_mem_malloc(count * size);
    if (p != NULL) {
        memset(p, 0, count * size);
    }
    return p;
}

/* bugreport.c's resend list (bugreport_set_list_memory): the arena, else malloc; the free takes either. */
void *net_3ds_list_alloc(size_t size) {
    return arena_take(size);
}

void net_3ds_list_free(void *p) {
    if (p == NULL) {
        return;
    }
    if (arena_owns(p)) {
        LightLock_Lock(&sArenaLock);
        net_arena_free(p);
        LightLock_Unlock(&sArenaLock);
    } else {
        free(p);
    }
}

/* DKR_TLS_ARENA: the sending thread's callocs (mbedTLS's record buffers and certificates) come from the arena. A
 * depth per thread, as begin and end nest. Counted for net_3ds_mem_text. */
static __thread int sTlsDepth;
static int sTlsOn = -1;
static unsigned long sTlsAllocs, sTlsMisses;

int net_3ds_tls_routed(void) {
    return sTlsDepth > 0;
}

void *net_3ds_tls_alloc(size_t size) {
    void *p = arena_take(size);
    if (p != NULL) {
        sTlsAllocs++;
    } else {
        sTlsMisses++;
    }
    return p;
}

int net_3ds_tls_owns(const void *p) {
    return arena_owns(p);
}

void net_3ds_tls_free(void *p) {
    LightLock_Lock(&sArenaLock);
    net_arena_free(p);
    LightLock_Unlock(&sArenaLock);
}

void net_3ds_arena_off(int off) {
    sArenaOff = off;
}

/* Start-up (net_3ds_reserve): the arena's block, before the game fills the heap. */
static void arena_reserve(void) {
    int kb = plat_switch("DKR_NET_ARENA_KB", plat_old_3ds() ? 320 : 0);
    static void *block;
    if (kb <= 0 || block != NULL) {
        return;
    }
    block = malloc((size_t) kb * 1024);
    plat_heap_name(block, "network arena");
    if (block != NULL) {
        net_arena_init(block, (size_t) kb * 1024);
        sArenaOn = 1;
    }
    plat_log("network: arena %d KB for libcurl kept from start-up%s", kb, block != NULL ? "" : " (did not fit)");
}

void net_3ds_mem_text(char *out, size_t size) {
    char arena[160] = "";
    size_t used;
    out[0] = '\0';
    if (sArenaOn) {
        NetArenaStats st;
        LightLock_Lock(&sArenaLock);
        net_arena_stats(&st);
        LightLock_Unlock(&sArenaLock);
        snprintf(arena, sizeof(arena),
                 "; arena %lu KB: most used %lu KB, largest free %lu KB, %lu to malloc%s; TLS callocs %lu in it, %lu "
                 "not",
                 (unsigned long) (st.size / 1024), (unsigned long) (st.peak / 1024),
                 (unsigned long) (st.largest / 1024), sArenaFallbacks, sArenaOff ? " (off for this send)" : "",
                 sTlsAllocs, sTlsMisses);
    }
    if (sCurlFailCount > 0) {
        snprintf(out, size, "; libcurl holds %lu KB (most %lu KB), %lu of its allocations failed, the first %lu bytes "
                            "with heap free %lu KB, largest block %lu KB",
                 sCurlHeld / 1024, sCurlPeak / 1024, sCurlFailCount, sCurlFailed, sCurlFailFree, sCurlFailLargest);
    } else if (sCurlPeak > 0) {
        snprintf(out, size, "; libcurl holds %lu KB (most %lu KB)", sCurlHeld / 1024, sCurlPeak / 1024);
    }
    used = strlen(out);
    if (used < size) {
        snprintf(out + used, size - used, "%s", arena);
    }
}

int net_3ds_begin(char *error, size_t errorSize) {
    static int sCurlReady;
    u32 wifi = 0;
    u32 socSize = 0x100000;
    int status = 0;

    if (R_SUCCEEDED(acInit())) {
        ACU_GetWifiStatus(&wifi);
        acExit();
        if (wifi == 0) {
            snprintf(error, errorSize, "no Wi-Fi connection");
            return -1;
        }
    }
    LightLock_Lock(&sLock);
    if (sUsers == 0) {
        // The network buffer comes from the heap the game also uses; take less if a full one does not fit.
        int made = sSocBuffer == NULL;
        while (sSocBuffer == NULL && socSize >= 0x40000) {
            sSocBuffer = memalign(0x1000, socSize);
            plat_heap_name(sSocBuffer, "socket buffer");
            if (sSocBuffer == NULL) {
                socSize /= 2;
            } else {
                sSocSize = socSize;
            }
        }
        if (sSocBuffer == NULL) {
            snprintf(error, errorSize, "not enough memory for the network");
            status = -1;
        } else if (R_FAILED(socInit(sSocBuffer, sSocSize))) {
            free(sSocBuffer);
            plat_heap_name(NULL, "socket buffer");
            sSocBuffer = NULL;
            sSocSize = 0;
            snprintf(error, errorSize, "could not start the network");
            status = -1;
        } else {
            plat_log("network: socket buffer %lu KB (%s)", (unsigned long) (sSocSize / 1024),
                     made ? "new" : "kept (DKR_NET_SOC_KEEP)");
            sslcInit(0); // For the TLS library's random numbers.
            if (!sCurlReady) {
                if (plat_switch("DKR_NET_MEMLOG", 1) != 0 || sArenaOn) { // The arena needs these hooks too
                    curl_global_init_mem(CURL_GLOBAL_DEFAULT, curl_mem_malloc, curl_mem_free, curl_mem_realloc,
                                         curl_mem_strdup, curl_mem_calloc);
                } else {
                    curl_global_init(CURL_GLOBAL_DEFAULT);
                }
                sCurlReady = 1;
            }
            sCurlPeak = sCurlHeld;
            sCurlFailed = sCurlFailCount = 0;
        }
    }
    if (status == 0 && sUsers++ == 0) {
        plat_3ds_hold_sleep(1);
    }
    LightLock_Unlock(&sLock);
    if (status == 0) {
        if (sTlsOn < 0) {
            sTlsOn = plat_switch("DKR_TLS_ARENA", 1) != 0;
        }
        if (sTlsOn && sArenaOn) {
            sTlsDepth++; // DKR_TLS_ARENA: this thread's callocs from the arena until net_3ds_end
        }
        // Old 3DS: the game waits while the transfer runs (DKR_NET_HOLD), and the sender then steps below it.
        if (plat_3ds_hold_game_for_net(1) && plat_old_3ds()) {
            held_priority(1);
        }
    }
    return status;
}

void net_3ds_end(void) {
    if (sTlsDepth > 0) {
        sTlsDepth--; // (Blocks given out stay the arena's until freed, whichever thread frees them)
    }
    held_priority(0); // Back to its own priority before the game goes on
    plat_3ds_hold_game_for_net(0);
    LightLock_Lock(&sLock);
    if (sUsers > 0 && --sUsers == 0) {
        sslcExit();
        socExit();
        if (!soc_keep()) {
            free(sSocBuffer);
            plat_heap_name(NULL, "socket buffer");
            sSocBuffer = NULL;
            sSocSize = 0;
        }
        plat_3ds_hold_sleep(0);
    }
    LightLock_Unlock(&sLock);
}

const char *net_3ds_ca_file(void) {
    struct stat st;
    return stat(CA_FILE_PATH, &st) == 0 ? CA_FILE_PATH : NULL;
}

const char *net_3ds_ca_pem(void) {
    return sGithubCaPem;
}
