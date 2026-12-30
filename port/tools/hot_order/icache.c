/*
 * A 16 KB, 4-way, 32-byte-line instruction cache (one Old 3DS core's) fed with the recorded races of trace_plugin.c.
 *
 *   icache sim NM RACES [MAP] [TOP]           misses a frame as linked, or with the functions where MAP puts them
 *   icache order NM RACES SECONDS SEED OUT [FIXED|-] [SIZES]
 *                                             search the order that misses least (simulated annealing); FIXED: names
 *                                             that come first, in that order; SIZES: "size name" of the
 *                                             functions the console's ELF has: only these are placed
 *
 * NM: `nm -n -S` of the recorded ELF. RACES: a text file, one race a line: "blocks.txt thread.bin frames first count"
 * (frames recorded, and the first and number of them to use). MAP and FIXED: "hexaddress name" lines (OUT is one).
 * A missed line replaces a random way: which rule the ARM11 MPCore has set is not known, and an order found with one
 * rule was as good with the other (LRU).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SETS 128
#define WAYS 4
#define LINE 32u
#define MAX_FUNCS 40000
#define MAX_BLOCKS 2000000
#define MIN_RUNS 0.1 // Blocks run a frame that make a function worth placing

typedef struct {
    uint32_t addr, size; // As recorded
    uint32_t at, room;   // Where the layout puts it, and the bytes it takes there (the console's size)
    long blocks, misses, instrs;
    char name[128];
} Func;

typedef struct {
    uint32_t addr, bytes, instrs;
    int func;
} Block;

static Func sFuncs[MAX_FUNCS];
static int sNumFuncs;
static Block sBlocks[MAX_BLOCKS];
static uint32_t sFirstLine[MAX_BLOCKS], sLastLine[MAX_BLOCKS];
static int sNumBlocks;
static uint32_t *sRun; // Every race's blocks, one race after the other
static long sRunLen;
static double sFrames;
static int sOrder[MAX_FUNCS], sNumOrder; // First function of each unit
static int sNextCopy[MAX_FUNCS]; // A function's next copy (GCC's name.constprop.0 and so on): -1 or its index
static uint32_t sRandom = 88172645;

static uint32_t next_random(void) {
    sRandom ^= sRandom << 13;
    sRandom ^= sRandom >> 17;
    sRandom ^= sRandom << 5;
    return sRandom;
}

static FILE *open_or_die(const char *path, const char *mode) {
    FILE *f = fopen(path, mode);
    if (f == NULL) {
        perror(path);
        exit(2);
    }
    return f;
}

static int by_misses(const void *a, const void *b) {
    long d = ((const Func *) b)->misses - ((const Func *) a)->misses;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static void read_funcs(const char *path) {
    FILE *f = open_or_die(path, "r");
    char line[2000], name[1500], type;
    unsigned addr, size;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%x %x %c %1499s", &addr, &size, &type, name) != 4 || !strchr("tTwW", type)) {
            continue;
        }
        if (sNumFuncs > 0 && sFuncs[sNumFuncs - 1].addr == addr) {
            continue; // Another name for the same code
        }
        if (sNumFuncs == MAX_FUNCS) {
            break;
        }
        sFuncs[sNumFuncs].addr = sFuncs[sNumFuncs].at = addr;
        sFuncs[sNumFuncs].size = sFuncs[sNumFuncs].room = size;
        snprintf(sFuncs[sNumFuncs].name, sizeof(sFuncs[0].name), "%.127s", name);
        sNumFuncs++;
    }
    fclose(f);
}

static int func_at(uint32_t addr) {
    int lo = 0, hi = sNumFuncs;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (sFuncs[mid].addr <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    lo--;
    return lo >= 0 && addr < sFuncs[lo].addr + sFuncs[lo].size ? lo : -1;
}

static int func_named(const char *name) {
    int i;
    for (i = 0; i < sNumFuncs; i++) {
        if (strcmp(sFuncs[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void read_races(const char *path) {
    FILE *list = open_or_die(path, "r");
    char blocks[500], run[500];
    double frames, first, count;
    while (fscanf(list, "%499s %499s %lf %lf %lf", blocks, run, &frames, &first, &count) == 5) {
        int base = sNumBlocks;
        unsigned id;
        unsigned long addr, bytes;
        size_t instrs;
        long total, from, n, i;
        FILE *f = open_or_die(blocks, "r");
        while (fscanf(f, "%u %lx %zu %lu", &id, &addr, &instrs, &bytes) == 4) {
            Block *b;
            if (base + (long) id >= MAX_BLOCKS) {
                fprintf(stderr, "too many blocks\n");
                exit(2);
            }
            b = &sBlocks[base + id];
            b->addr = (uint32_t) addr;
            b->bytes = (uint32_t) bytes;
            b->instrs = (uint32_t) instrs;
            b->func = func_at((uint32_t) addr);
            if (base + (int) id >= sNumBlocks) {
                sNumBlocks = base + (int) id + 1;
            }
        }
        fclose(f);
        f = open_or_die(run, "rb");
        fseek(f, 0, SEEK_END);
        total = ftell(f) / 4;
        from = (long) (total * (first / frames));
        n = (long) (total * (count / frames));
        fseek(f, from * 4, SEEK_SET);
        sRun = realloc(sRun, (sRunLen + n) * 4);
        n = (long) fread(sRun + sRunLen, 4, n, f);
        fclose(f);
        for (i = 0; i < n; i++) {
            sRun[sRunLen + i] += base;
        }
        sRunLen += n;
        sFrames += count;
    }
    fclose(list);
}

/* Misses over all races with the functions at their .at. count: also add them up by function. */
static long simulate(int count) {
    static uint32_t tags[SETS][WAYS];
    uint32_t r = 12345;
    long misses = 0, i;
    int b;
    memset(tags, 0xFF, sizeof(tags));
    for (b = 0; b < sNumBlocks; b++) {
        uint32_t a = sBlocks[b].addr;
        if (sBlocks[b].func >= 0) {
            a += sFuncs[sBlocks[b].func].at - sFuncs[sBlocks[b].func].addr;
        }
        sFirstLine[b] = a >> 5;
        sLastLine[b] = (a + sBlocks[b].bytes - 1) >> 5;
    }
    for (i = 0; i < sRunLen; i++) {
        uint32_t id = sRun[i], line;
        long before = misses;
        for (line = sFirstLine[id]; line <= sLastLine[id]; line++) {
            uint32_t *set = tags[line % SETS];
            if (set[0] == line || set[1] == line || set[2] == line || set[3] == line) {
                continue;
            }
            misses++;
            r = r * 1664525 + 1013904223;
            set[(r >> 16) % WAYS] = line;
        }
        if (count && sBlocks[id].func >= 0) {
            Func *f = &sFuncs[sBlocks[id].func];
            f->blocks++;
            f->misses += misses - before;
            f->instrs += sBlocks[id].instrs;
        }
    }
    return misses;
}

static void place(void) {
    uint32_t at = 0x4000000; // Clear of everything recorded; only the address modulo 4 KB matters
    int i, f;
    for (i = 0; i < sNumOrder; i++) {
        for (f = sOrder[i]; f >= 0; f = sNextCopy[f]) {
            sFuncs[f].at = at;
            at += (sFuncs[f].room + 3) & ~3u;
        }
        at = (at + LINE - 1) & ~(LINE - 1u); // As the link's ALIGN: a small change in one function moves no other
    }
}

static int same_base(const char *a, const char *b) {
    size_t n = strcspn(a, ".");
    return n == strcspn(b, ".") && strncmp(a, b, n) == 0;
}

/* Adds function i to the order: as a new unit, or behind the unit's other copies (the link's order file names a
 * function without GCC's suffix, whose numbers change from build to build, so its copies lie together). */
static void add_to_order(int i) {
    int u, f;
    sNextCopy[i] = -1;
    for (u = 0; u < sNumOrder; u++) {
        if (same_base(sFuncs[sOrder[u]].name, sFuncs[i].name)) {
            for (f = sOrder[u]; sNextCopy[f] >= 0; f = sNextCopy[f]) {
            }
            sNextCopy[f] = i;
            return;
        }
    }
    sOrder[sNumOrder++] = i;
}

static void print_total(const char *what, long misses) {
    long instrs = 0, i;
    for (i = 0; i < sRunLen; i++) {
        instrs += sBlocks[sRun[i]].instrs;
    }
    printf("%s: %.0f misses a frame, %.0f instructions, one in %.1f\n", what, misses / sFrames, instrs / sFrames,
           (double) instrs / misses);
}

static void read_map(const char *path) {
    FILE *f = open_or_die(path, "r");
    unsigned addr;
    char name[1500];
    while (fscanf(f, "%x %1499s", &addr, name) == 2) {
        int i = func_named(name);
        if (i >= 0) {
            sFuncs[i].at = addr;
        }
    }
    fclose(f);
}

static void search(double seconds, const char *out, const char *fixed, const char *sizes) {
    static char placed[MAX_FUNCS], elsewhere[MAX_FUNCS], hotFunc[MAX_FUNCS];
    static int saved[MAX_FUNCS], best[MAX_FUNCS];
    long cur, bestMisses, tries = 0;
    double hot;
    clock_t start, end;
    int numFixed, i;
    FILE *f;
    char name[1500];
    unsigned value;

    cur = simulate(1);
    print_total("as linked", cur);
    if (sizes != NULL) {
        memset(elsewhere, 1, sizeof(elsewhere));
        f = open_or_die(sizes, "r");
        while (fscanf(f, "%u %1499s", &value, name) == 2) {
            if ((i = func_named(name)) >= 0) {
                sFuncs[i].room = value;
                elsewhere[i] = 0;
            }
        }
        fclose(f);
    }
    if (fixed != NULL) {
        f = open_or_die(fixed, "r");
        while (fscanf(f, "%x %1499s", &value, name) == 2) {
            if ((i = func_named(name)) >= 0 && !placed[i]) {
                placed[i] = 1;
                add_to_order(i);
            }
        }
        fclose(f);
    }
    numFixed = sNumOrder;
    // The system's libraries (libc, libpthread: mapped far above the game) are not the console's
    for (i = 0; i < sNumFuncs; i++) {
        hotFunc[i] = !elsewhere[i] && sFuncs[i].addr < 0x1000000 && sFuncs[i].blocks > sFrames * MIN_RUNS;
    }
    for (i = 0; i < sNumFuncs; i++) {
        int copy, wanted = hotFunc[i];
        // The link takes a function's rarely run copies along with the others
        for (copy = 0; copy < sNumFuncs && !wanted && !elsewhere[i]; copy++) {
            wanted = hotFunc[copy] && same_base(sFuncs[copy].name, sFuncs[i].name);
        }
        if (wanted && !placed[i]) {
            add_to_order(i);
        }
    }
    if (sNumOrder - numFixed < 5) {
        fprintf(stderr, "nothing to order\n");
        exit(2);
    }
    place();
    cur = bestMisses = simulate(0);
    memcpy(best, sOrder, sizeof(best));
    hot = cur * 0.002;
    start = clock();
    end = start + (clock_t) (seconds * CLOCKS_PER_SEC);
    while (clock() < end) {
        double t = hot * pow(0.01, (double) (clock() - start) / (end - start));
        int moved[4], n = 1 + next_random() % 3, span = sNumOrder - numFixed - n, from, to;
        long misses;
        memcpy(saved, sOrder, sNumOrder * sizeof(int));
        from = numFixed + next_random() % (span + 1);
        memcpy(moved, sOrder + from, n * sizeof(int));
        memmove(sOrder + from, sOrder + from + n, (sNumOrder - from - n) * sizeof(int));
        to = numFixed + next_random() % (span + 1);
        memmove(sOrder + to + n, sOrder + to, (sNumOrder - n - to) * sizeof(int));
        memcpy(sOrder + to, moved, n * sizeof(int));
        place();
        misses = simulate(0);
        tries++;
        if (misses <= cur || exp((cur - misses) / t) * 4294967296.0 > next_random()) {
            cur = misses;
            if (misses < bestMisses) {
                bestMisses = misses;
                memcpy(best, sOrder, sizeof(best));
            }
        } else {
            memcpy(sOrder, saved, sNumOrder * sizeof(int));
        }
    }
    memcpy(sOrder, best, sizeof(best));
    place();
    print_total("ordered", bestMisses);
    printf("%d functions, %d of them fixed, %ld orders tried\n", sNumOrder, numFixed, tries);
    f = open_or_die(out, "w");
    for (i = 0; i < sNumOrder; i++) {
        int c;
        for (c = sOrder[i]; c >= 0; c = sNextCopy[c]) {
            fprintf(f, "%x %s\n", sFuncs[c].at, sFuncs[c].name);
        }
    }
    fclose(f);
}

int main(int argc, char **argv) {
    if (argc >= 4 && strcmp(argv[1], "sim") == 0) {
        int top = argc > 5 ? atoi(argv[5]) : 0, i;
        read_funcs(argv[2]);
        read_races(argv[3]);
        if (argc > 4 && strcmp(argv[4], "-") != 0) {
            read_map(argv[4]);
        }
        print_total("misses", simulate(1));
        qsort(sFuncs, sNumFuncs, sizeof(Func), by_misses);
        for (i = 0; i < top && i < sNumFuncs; i++) {
            printf("%7.0f misses %8.0f instructions %6u bytes  %s\n", sFuncs[i].misses / sFrames,
                   sFuncs[i].instrs / sFrames, sFuncs[i].size, sFuncs[i].name);
        }
        return 0;
    }
    if (argc >= 7 && strcmp(argv[1], "order") == 0) {
        read_funcs(argv[2]);
        read_races(argv[3]);
        sRandom ^= (uint32_t) atoi(argv[5]) * 2654435761u;
        search(atof(argv[4]), argv[6], argc > 7 && strcmp(argv[7], "-") != 0 ? argv[7] : NULL,
               argc > 8 ? argv[8] : NULL);
        return 0;
    }
    fprintf(stderr, "usage: icache sim NM RACES [MAP|-] [TOP] | icache order NM RACES SECONDS SEED OUT [FIXED|-] [SIZES]\n");
    return 2;
}
