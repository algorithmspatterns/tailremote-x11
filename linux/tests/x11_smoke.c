/* Manual smoke test for the X11 backend: lists displays, captures ~2 s, dumps one frame as PPM,
 * and (with --input) moves the pointer and restores it. */
#include "tr_capture.h"
#include "tr_input.h"
#include <X11/Xlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int frames, settles;
static const char *out_path;

static void on_frame(const tr_frame_t *f, void *ud) {
    (void)ud;
    if (f->is_settle) { atomic_fetch_add(&settles, 1); return; }
    if (atomic_fetch_add(&frames, 1) == 0 && out_path) {
        FILE *fp = fopen(out_path, "wb");
        if (!fp) return;
        fprintf(fp, "P6\n%u %u\n255\n", f->width, f->height);
        for (uint32_t y = 0; y < f->height; y++) {
            const uint8_t *row = f->shm_data + (size_t)y * f->stride;
            for (uint32_t x = 0; x < f->width; x++) {
                uint8_t px[3] = {row[x * 4 + 2], row[x * 4 + 1], row[x * 4 + 0]};
                fwrite(px, 1, 3, fp);
            }
        }
        fclose(fp);
        printf("frame %ux%u stride=%u fmt=%08x -> %s\n", f->width, f->height, f->stride, f->drm_format, out_path);
    }
}

int main(int argc, char **argv) {
    out_path = argc > 1 ? argv[1] : NULL;
    bool test_input = argc > 2 && strcmp(argv[2], "--input") == 0;
    tr_display_t d[8];
    int n = tr_capture_list_displays(d, 8);
    printf("displays: %d\n", n);
    for (int i = 0; i < n; i++)
        printf("  %s %dx%d+%d+%d %dHz primary=%d\n", d[i].id, d[i].width, d[i].height, d[i].x, d[i].y, d[i].refresh_hz, d[i].primary);
    tr_capture_t *cap = tr_capture_create(NULL, 60, on_frame, NULL);
    if (!cap || tr_capture_start(cap) != 0) { fprintf(stderr, "capture start failed\n"); return 1; }
    sleep(1);
    tr_capture_request_settle(cap);
    sleep(1);
    tr_capture_destroy(cap);
    printf("frames=%d settle=%d (2 s, idle desktop => few frames expected)\n", frames, settles);

    if (test_input) {
        Display *dpy = XOpenDisplay(NULL);
        Window r, c; int rx, ry, wx, wy; unsigned m;
        XQueryPointer(dpy, DefaultRootWindow(dpy), &r, &c, &rx, &ry, &wx, &wy, &m);
        tr_input_t *in = tr_input_create();
        tr_input_mouse_move(in, 0.25, 0.75);
        usleep(100000);
        int ax, ay;
        XQueryPointer(dpy, DefaultRootWindow(dpy), &r, &c, &ax, &ay, &wx, &wy, &m);
        printf("pointer moved to %d,%d (expected ~%d,%d)\n", ax, ay, (int)(0.25 * (d[0].width - 1)) + d[0].x, (int)(0.75 * (d[0].height - 1)) + d[0].y);
        tr_input_mouse_move(in, (double)(rx - d[0].x) / (d[0].width - 1), (double)(ry - d[0].y) / (d[0].height - 1));
        tr_input_destroy(in);
        XCloseDisplay(dpy);
    }
    return 0;
}
