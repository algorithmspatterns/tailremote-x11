/* Manual test: type UTF-8 text via tr_input_type_text into our own focused window and
 * verify the received keysyms. Refuses to type if it cannot get the input focus. */
#include "tr_input.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

static const char *g_text;
static volatile int g_done;
static void *typer(void *arg) {
    (void)arg;
    tr_input_t *in = tr_input_create();
    tr_input_type_text(in, g_text);
    tr_input_destroy(in);
    g_done = 1;
    return NULL;
}

static unsigned long expected_ks(unsigned cp) {
    if (cp == ' ') return XK_space;
    return cp <= 0xFF ? cp : (0x01000000ul | cp);
}

int main(void) {
    const char *text = "Привет, world! ёЁ €";
    Display *d = XOpenDisplay(NULL);
    Window prev; int prev_rev;
    XGetInputFocus(d, &prev, &prev_rev);
    XSetWindowAttributes a; a.override_redirect = True; a.background_pixel = 0x3050d0;
    Window w = XCreateWindow(d, DefaultRootWindow(d), 20, 20, 300, 40, 0, CopyFromParent, InputOutput,
                             CopyFromParent, CWOverrideRedirect | CWBackPixel, &a);
    XSelectInput(d, w, KeyPressMask);
    XMapRaised(d, w);
    XSync(d, False);
    usleep(100000);
    XSetInputFocus(d, w, RevertToParent, CurrentTime);
    XSync(d, False);
    usleep(50000);
    Window f; int rev;
    XGetInputFocus(d, &f, &rev);
    if (f != w) { puts("could not get focus; NOT typing"); return 2; }

    g_text = text;
    pthread_t th;
    pthread_create(&th, NULL, typer, NULL);
    /* Behave like a normal client: handle events as they arrive. */
    unsigned long got[64]; int ng = 0;
    int idle_after_done = 0;
    while (ng < 64 && idle_after_done < 50) {
        while (XPending(d) && ng < 64) {
            XEvent e; XNextEvent(d, &e);
            if (e.type == MappingNotify) { XRefreshKeyboardMapping(&e.xmapping); continue; }
            if (e.type == KeyPress) got[ng++] = XLookupKeysym(&e.xkey, 0);
        }
        usleep(1000);
        if (g_done) idle_after_done++;
    }
    pthread_join(th, NULL);
    XSetInputFocus(d, prev, RevertToParent, CurrentTime);
    XDestroyWindow(d, w);
    XSync(d, False);

    /* decode expected */
    unsigned long exp[64]; int ne = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        unsigned cp; int l = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : 3;
        cp = l == 1 ? p[0] : l == 2 ? ((p[0] & 0x1Fu) << 6) | (p[1] & 0x3F)
                                    : ((p[0] & 0x0Fu) << 12) | ((p[1] & 0x3Fu) << 6) | (p[2] & 0x3F);
        exp[ne++] = expected_ks(cp); p += l;
    }
    int ok = ng == ne;
    for (int i = 0; ok && i < ne; i++) ok = got[i] == exp[i];
    printf("expected %d keys, received %d: %s\n", ne, ng, ok ? "MATCH" : "MISMATCH");
    if (!ok) for (int i = 0; i < ng; i++) printf("  got %lx exp %lx\n", got[i], i < ne ? exp[i] : 0);
    return ok ? 0 : 1;
}
