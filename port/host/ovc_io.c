/* DKR_OBJ_VIEW_COUNT's radius table on disk (port/src/game/obj_view_count.c is game code, without stdio). */
#include <stdio.h>

int port_ovc_io_load(const char *path, unsigned int *keys, float *radii, int max) {
    FILE *f = fopen(path, "r");
    int n = 0;
    if (f == NULL) {
        return -1;
    }
    while (n < max && fscanf(f, "%u %f", &keys[n], &radii[n]) == 2) {
        n++;
    }
    fclose(f);
    return n;
}

int port_ovc_io_save(const char *path, const unsigned int *keys, const float *radii, int n) {
    FILE *f = fopen(path, "w");
    int i;
    if (f == NULL) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        fprintf(f, "%u %.3f\n", keys[i], radii[i]);
    }
    fclose(f);
    return n;
}
