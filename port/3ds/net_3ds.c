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

#define CA_FILE_PATH "sdmc:/3ds/dkr/cacert.pem"

static LightLock sLock = 1; // Unlocked (LightLock_Init) before anything runs.
static int sUsers;
static u32 *sSocBuffer;
static u32 sSocSize;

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
    unsigned long low = 0, high = heap_free_kb_now() + 1;
    while (high - low > 4) {
        unsigned long mid = (low + high) / 2;
        void *p = malloc(mid * 1024);
        if (p != NULL) {
            free(p);
            low = mid;
        } else {
            high = mid;
        }
    }
    return low;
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
        sCurlHeld += malloc_usable_size(p);
        if (sCurlHeld > sCurlPeak) {
            sCurlPeak = sCurlHeld;
        }
    } else {
        sCurlHeld -= malloc_usable_size(p);
    }
}

static void *curl_mem_malloc(size_t size) {
    void *p = malloc(size);
    curl_counted(p, size, 1);
    return p;
}

static void curl_mem_free(void *p) {
    if (p != NULL) {
        curl_counted(p, 0, 0);
        free(p);
    }
}

static void *curl_mem_realloc(void *old, size_t size) {
    size_t had = old != NULL ? malloc_usable_size(old) : 0;
    void *p = realloc(old, size);
    if (p != NULL || size == 0) {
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
    void *p = calloc(count, size);
    curl_counted(p, count * size, 1);
    return p;
}

void net_3ds_mem_text(char *out, size_t size) {
    out[0] = '\0';
    if (sCurlFailCount > 0) {
        snprintf(out, size, "; libcurl holds %lu KB (most %lu KB), %lu of its allocations failed, the first %lu bytes "
                            "with heap free %lu KB, largest block %lu KB",
                 sCurlHeld / 1024, sCurlPeak / 1024, sCurlFailCount, sCurlFailed, sCurlFailFree, sCurlFailLargest);
    } else if (sCurlPeak > 0) {
        snprintf(out, size, "; libcurl holds %lu KB (most %lu KB)", sCurlHeld / 1024, sCurlPeak / 1024);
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
                if (plat_switch("DKR_NET_MEMLOG", 1) != 0) {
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
        // Old 3DS: the game waits while the transfer runs (DKR_NET_HOLD), and the sender then steps below it.
        if (plat_3ds_hold_game_for_net(1) && plat_old_3ds()) {
            held_priority(1);
        }
    }
    return status;
}

void net_3ds_end(void) {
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
