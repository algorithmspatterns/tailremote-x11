/* Manual test: the host side must survive the independent desktop going away while it
 * is being captured and controlled, and must be able to start it again.
 * Do not run it while you use the desktop: it closes it. */
#include "tr_capture.h"
#include "tr_input.h"
#include "x11/tr_x11_desktop.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int round_no;
static atomic_int frames;
static void on_frame(const tr_frame_t *f, void *ud) { (void)f; (void)ud; atomic_fetch_add(&frames, 1); }

static void *send_input(void *in) {
    if (round_no == 2) tr_input_mouse_move(in, 0.5, 0.5); /* exactly one call: dead, not yet dropped */
    for (int i = 0; round_no != 2 && i < 5; i++) { tr_input_mouse_move(in, 0.5, 0.5); tr_input_key(in, "KeyA", i & 1, 0); usleep(20000); }
    return NULL;
}

int main(int argc, char **argv) {
    /* ensure() starts /proc/self/exe as the session process */
    if (argc > 1 && strcmp(argv[1], "desktop") == 0) return tr_x11_desktop_cmd(argc - 2, argv + 2);
    char name[32], id[64];
    tr_x11_desktop_enable(true);
    if (tr_x11_desktop_display(name, sizeof name)) { puts("desktop already running; not touching it"); return 2; }
    alarm(50); /* a deadlock must fail the test */
    for (int round = 1; round <= 3; round++) {
        if (tr_capture_ensure_headless(1280, 800, 60, 1.0f, id, sizeof id) != 0) { puts("ensure failed"); return 1; }
        round_no = round;
        atomic_store(&frames, 0);
        tr_capture_t *cap = tr_capture_create(id, 60, on_frame, NULL);
        tr_input_t *in = tr_input_create_for_display(id);
        if (tr_capture_start(cap) != 0) { puts("capture failed"); return 1; }
        for (int i = 0; i < 20; i++) { tr_input_mouse_move(in, i / 20.0, 0.5); usleep(30000); }
        int before = atomic_load(&frames);
        if (tr_x11_desktop_stop() != 0) { puts("stop failed"); return 1; }
        /* As in the host: one thread sends input and sees the lost connection, another cleans up. */
        pthread_t th;
        pthread_create(&th, NULL, send_input, in);
        pthread_join(th, NULL);
        tr_input_destroy(in);
        tr_capture_destroy(cap);
        printf("round %d: %d frames, desktop closed, host side alive\n", round, before);
        fflush(stdout);
        if (before < 5) return 1;
    }
    puts("OK");
    return 0;
}
