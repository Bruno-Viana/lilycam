/* Host-side preview: runs the exact on-device filter code on a raw RGBA frame.
 * usage: host_preview in.rgba(640x360) outprefix   -> outprefix_<look>.rgba */
#include <stdio.h>
#include <stdlib.h>
#include "../src/filter.h"

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s in.rgba outprefix\n", argv[0]); return 1; }
    static uint32_t src[FW * FH], dst[FW * FH];
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(src, 4, FW * FH, f) != FW * FH) { fprintf(stderr, "bad input\n"); return 1; }
    fclose(f);
    filter_init();
    for (int i = 0; i < LOOK_COUNT; i++) {
        filter_set_look(i);
        filter_prepare(src, FW);
        filter_rows(src, FW, dst, FW, 0, FH);
        char path[512];
        snprintf(path, sizeof path, "%s_%d_%s.rgba", argv[2], i, LOOKS[i].name);
        FILE *o = fopen(path, "wb"); fwrite(dst, 4, FW * FH, o); fclose(o);
    }
    return 0;
}
