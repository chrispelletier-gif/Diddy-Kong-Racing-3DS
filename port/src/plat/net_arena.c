/* DKR_NET_ARENA: see net_arena.h. */
#include "net_arena.h"

#include <stdint.h>
#include <string.h>

/* Each block: a 16-byte header, then its data (16-byte aligned). Blocks follow one another to the arena's end. */
typedef struct Block {
    uint32_t size; /* Header included, a multiple of 16 */
    uint32_t used; /* 1 given out, 0 free */
    uint32_t magic;
    uint32_t pad;
} Block;

#define HEADER ((size_t) sizeof(Block))
#define MAGIC 0x4E415245u /* "NARE" */
#define MIN_BLOCK (HEADER + 16)

static unsigned char *sBase;
static size_t sSize, sUsed, sPeak;
static unsigned long sAllocs, sMisses;

static Block *first(void) {
    return (Block *) sBase;
}

static Block *next_of(Block *b) {
    unsigned char *n = (unsigned char *) b + b->size;
    return n < sBase + sSize ? (Block *) n : NULL;
}

static size_t round16(size_t size) {
    return (size + 15) & ~(size_t) 15;
}

void net_arena_init(void *memory, size_t bytes) {
    uintptr_t start = ((uintptr_t) memory + 15) & ~(uintptr_t) 15;
    sBase = NULL;
    sSize = sUsed = sPeak = 0;
    sAllocs = sMisses = 0;
    if (memory == NULL || bytes < start - (uintptr_t) memory + MIN_BLOCK) {
        return;
    }
    sBase = (unsigned char *) start;
    sSize = (bytes - (start - (uintptr_t) memory)) & ~(size_t) 15;
    first()->size = (uint32_t) sSize;
    first()->used = 0;
    first()->magic = MAGIC;
}

int net_arena_owns(const void *p) {
    return sBase != NULL && (const unsigned char *) p > sBase && (const unsigned char *) p < sBase + sSize;
}

/* Cuts b to need bytes when the rest is big enough to be a block of its own. */
static void split(Block *b, size_t need) {
    if (b->size >= need + MIN_BLOCK) {
        Block *rest = (Block *) ((unsigned char *) b + need);
        rest->size = (uint32_t) (b->size - need);
        rest->used = 0;
        rest->magic = MAGIC;
        b->size = (uint32_t) need;
    }
}

/* Merges the free blocks that follow b into it. */
static void merge_forward(Block *b) {
    Block *n;
    while ((n = next_of(b)) != NULL && !n->used) {
        b->size += n->size;
#ifdef NET_ARENA_BREAK_MERGE
        break; /* Broken on purpose (rule K6): only the first free neighbour merged, never the ones after it */
#endif
    }
}

void *net_arena_alloc(size_t size) {
    size_t need;
    Block *b;
    if (sBase == NULL || size > sSize) {
        if (sBase != NULL) {
            sMisses++;
        }
        return NULL;
    }
    need = round16(size) + HEADER;
    if (need < MIN_BLOCK) {
        need = MIN_BLOCK;
    }
    for (b = first(); b != NULL; b = next_of(b)) {
        if (!b->used) {
            merge_forward(b); /* Frees merge here too, so a free block is always as big as it can be */
            if (b->size >= need) {
                split(b, need);
                b->used = 1;
                sUsed += b->size;
                if (sUsed > sPeak) {
                    sPeak = sUsed;
                }
                sAllocs++;
                return (unsigned char *) b + HEADER;
            }
        }
    }
    sMisses++;
    return NULL;
}

static Block *block_of(const void *p) {
    return (Block *) ((unsigned char *) p - HEADER);
}

void net_arena_free(void *p) {
    Block *b;
    if (p == NULL || !net_arena_owns(p)) {
        return;
    }
    b = block_of(p);
    if (b->magic != MAGIC || !b->used) {
        return; /* Not a block start, or freed twice: leave the arena as it is */
    }
    b->used = 0;
    sUsed -= b->size;
    merge_forward(b);
}

size_t net_arena_usable(const void *p) {
    return net_arena_owns(p) ? block_of(p)->size - HEADER : 0;
}

void *net_arena_realloc(void *p, size_t size) {
    Block *b = block_of(p), *n;
    size_t need = round16(size) + HEADER, had;
    void *moved;
    if (need < MIN_BLOCK) {
        need = MIN_BLOCK;
    }
    had = b->size;
    if (had >= need) {
        return p; /* Already big enough (kept as it is: curl's buffers grow, they seldom shrink) */
    }
    n = next_of(b);
    if (n != NULL && !n->used) {
        merge_forward(n);
        if (had + n->size >= need) {
            b->size += n->size;
            split(b, need);
            sUsed += b->size - had;
            if (sUsed > sPeak) {
                sPeak = sUsed;
            }
            return p;
        }
    }
    moved = net_arena_alloc(size);
    if (moved == NULL) {
        return NULL;
    }
    memcpy(moved, p, had - HEADER);
    net_arena_free(p);
    return moved;
}

void net_arena_stats(NetArenaStats *out) {
    Block *b;
    memset(out, 0, sizeof(*out));
    out->size = sSize;
    out->used = sUsed;
    out->peak = sPeak;
    out->allocs = sAllocs;
    out->misses = sMisses;
    for (b = sBase != NULL ? first() : NULL; b != NULL; b = next_of(b)) {
        if (!b->used) {
            /* Free neighbours count together, as the next allocation merges them */
            size_t run = 0;
            Block *c = b;
            while (c != NULL && !c->used) {
                run += c->size;
                c = next_of(c);
            }
            if (run - HEADER > out->largest) {
                out->largest = run - HEADER;
            }
        }
    }
}

int net_arena_check(void) {
    size_t total = 0, used = 0;
    Block *b;
    if (sBase == NULL) {
        return 1;
    }
    for (b = first(); b != NULL; b = next_of(b)) {
        if (b->magic != MAGIC || b->size < MIN_BLOCK || (b->size & 15) != 0 || total + b->size > sSize) {
            return 0;
        }
        total += b->size;
        used += b->used ? b->size : 0;
    }
    return total == sSize && used == sUsed;
}
