/*
 * DKR_TLS_ARENA (src/plat/alloc_route.h): calloc, malloc and free, defined by the game so that the TLS library's
 * calloc on the sending thread comes from the network arena, and free gives such blocks back to it. Each otherwise does
 * what libc's own does (newlib: calloc.o and malloc.o only call the _r functions with the thread's reent). Debug
 * builds only (RELEASE=1 has no sends and leaves these out, Makefile).
 */
#include <malloc.h>
#include <reent.h>
#include <stdlib.h>

#include "net_3ds.h"
#include "plat/alloc_route.h"

static void *heap_calloc(size_t count, size_t size) {
    return _calloc_r(_REENT, count, size);
}

static void heap_free(void *p) {
    _free_r(_REENT, p);
}

static const AllocRoute sRoute = { net_3ds_tls_alloc, net_3ds_tls_owns, net_3ds_tls_free, heap_calloc, heap_free };

void *malloc(size_t size) {
    return _malloc_r(_REENT, size);
}

void free(void *p) {
    alloc_route_free(&sRoute, p);
}

void *calloc(size_t count, size_t size) {
    return alloc_route_calloc(&sRoute, net_3ds_tls_routed(), count, size);
}
