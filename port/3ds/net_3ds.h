#ifndef PORT_NET_3DS_H
#define PORT_NET_3DS_H

#include <stddef.h>

/*
 * The network for bug reports and updates: Wi-Fi check, the socket service and the TLS random numbers, libcurl.
 * Each net_3ds_begin that returns 0 needs a net_3ds_end; the two users may overlap.
 */
int net_3ds_begin(char *error, size_t errorSize);
void net_3ds_end(void);

/*
 * Lowers the calling thread below every game thread (background=1), or puts its priority back (0). The updater and
 * the bug report run at a high priority so their buttons answer, but the TLS handshake, gzip, SHA-256 and the SD
 * writes then keep the game's core from running the game. Background work yields to the game instead. Calls do not nest.
 */
void net_3ds_background(int background);

/* DKR_NET_SOC_KEEP: takes the socket service's buffer at start-up on an Old 3DS (512 KB), kept for every send. */
void net_3ds_reserve(void);
/* The socket buffer's size (KB), 0 if none is made yet. */
unsigned long net_3ds_buffer_kb(void);

/* DKR_NET_MEMLOG: what libcurl holds and, if one of its allocations failed since net_3ds_begin, its size and the heap
 * at that moment ("; libcurl holds ..."), for send_errors.txt; "" if libcurl has allocated nothing. */
void net_3ds_mem_text(char *out, size_t size);

/* DKR_NET_ARENA_KB: 1 makes libcurl's next allocations skip the arena (Test run > Broken heap send test's control). */
void net_3ds_arena_off(int off);

/* DKR_NET_ARENA_KB: bugreport.c's resend list memory (bugreport_set_list_memory). */
void *net_3ds_list_alloc(size_t size);
void net_3ds_list_free(void *p);

/* DKR_TLS_ARENA (src/plat/alloc_route.h, 3ds/alloc_3ds.c): whether a calloc on this thread now comes from the arena
 * (between net_3ds_begin and net_3ds_end on the sending thread), and the arena's side of calloc and free. */
int net_3ds_tls_routed(void);
void *net_3ds_tls_alloc(size_t size);
int net_3ds_tls_owns(const void *p);
void net_3ds_tls_free(void *p);

/* Root certificates for libcurl: sdmc:/3ds/dkr/cacert.pem if it exists (net_3ds_ca_file), else the built in ones. */
const char *net_3ds_ca_file(void);
const char *net_3ds_ca_pem(void);

#endif
