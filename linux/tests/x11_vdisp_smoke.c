/* Manual test: create the TAILREMOTE virtual monitor, capture it once, remove it. */
#include "tr_capture.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int got;
static void on_frame(const tr_frame_t *f, void *ud) {
    const char *path = ud;
    if (f->is_settle || atomic_fetch_add(&got, 1) != 0) return;
    FILE *fp = fopen(path, "wb");
    fprintf(fp, "P6\n%u %u\n255\n", f->width, f->height);
    for (uint32_t y = 0; y < f->height; y++)
        for (uint32_t x = 0; x < f->width; x++) {
            const uint8_t *p = f->shm_data + (size_t)y * f->stride + x * 4;
            uint8_t px[3] = {p[2], p[1], p[0]};
            fwrite(px, 1, 3, fp);
        }
    fclose(fp);
    printf("captured %ux%u from TAILREMOTE\n", f->width, f->height);
}

int main(int argc, char **argv) {
    char name[64];
    if (tr_capture_ensure_headless(1280, 800, 60, 1.0f, name, sizeof name) != 0) { puts("ensure failed"); return 1; }
    tr_display_t d[8]; int n = tr_capture_list_displays(d, 8);
    for (int i = 0; i < n; i++) printf("  %s %dx%d+%d+%d headless=%d primary=%d\n", d[i].id, d[i].width, d[i].height, d[i].x, d[i].y, d[i].headless, d[i].primary);
    fflush(stdout);
    if (argc > 2) system(argv[2]);   /* hook: inspect WM state while it exists */
    tr_capture_t *cap = tr_capture_create(name, 30, on_frame, argc > 1 ? argv[1] : "/dev/null");
    tr_capture_start(cap); sleep(1); tr_capture_destroy(cap);
    printf("remove rc=%d\n", tr_capture_remove_headless(name));
    return 0;
}
