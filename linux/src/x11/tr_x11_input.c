/*
 * X11 input injection backend for TailRemote (XTest).
 *
 * Mouse coordinates arrive normalized to the streamed display; they are mapped
 * onto that XRandR monitor's rectangle in root-window space. Keys arrive as DOM
 * KeyboardEvent.code values and are injected as physical keys (evdev + 8 =
 * X keycode under the evdev/libinput driver), so the user's own layout
 * (e.g. us/ru switching) applies on the host exactly as for a local keyboard.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_input.h"
#include "tr_x11_common.h"
#include "tr_x11_desktop.h"
#include "tr_x11_keycodes.h"

#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct tr_input {
    pthread_mutex_t lock;
    Display *dpy;
    atomic_bool dead;        /* the X server went away */
    bool xtest_ok;
    char display_id[64];
    tr_display_t disp;
    int64_t disp_checked_us;
    uint64_t held_keys[4];   /* X keycodes 0..255 */
    uint32_t held_buttons;   /* bit per X button 1..9 */
    double wheel_acc_x;
    double wheel_acc_y;
    bool idle_inhibit;
};

static atomic_int g_idle_inhibit_count;
static atomic_bool g_last_target_desktop;

bool tr_x11_last_target_is_desktop(void) {
    return atomic_load(&g_last_target_desktop);
}

bool tr_x11_idle_inhibit_active(void) {
    return atomic_load(&g_idle_inhibit_count) > 0;
}

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static bool bit_get(const uint64_t bits[4], unsigned k) {
    return k < 256 && (bits[k >> 6] & (1ULL << (k & 63u))) != 0;
}

static void bit_set(uint64_t bits[4], unsigned k, bool on) {
    if (k >= 256) return;
    if (on) bits[k >> 6] |= 1ULL << (k & 63u);
    else bits[k >> 6] &= ~(1ULL << (k & 63u));
}

/* Refresh the target monitor geometry at most every 2 s (handles xrandr changes). */
static void refresh_display_locked(tr_input_t *in, bool force) {
    int64_t now = mono_us();
    if (!force && now - in->disp_checked_us < 2000000LL) return;
    in->disp_checked_us = now;
    tr_display_t d;
    if (tr_x11_resolve_display(in->dpy, in->display_id, &d)) in->disp = d;
}

/*
 * After a connection is lost, Xlib keeps that Display locked for the thread that saw the
 * error: any call from another thread, even XCloseDisplay, waits forever. So a dead
 * Display is only dropped: close its socket and leak the small structure.
 */
static void disconnect_locked(tr_input_t *in) {
    if (in->dpy) {
        if (atomic_load(&in->dead)) close(ConnectionNumber(in->dpy));
        else XCloseDisplay(in->dpy);
    }
    in->dpy = NULL;
    in->xtest_ok = false;
}

/* Connect to the X server that owns in->display_id. Held keys belong to the old server. */
static void connect_locked(tr_input_t *in) {
    disconnect_locked(in);
    memset(in->held_keys, 0, sizeof(in->held_keys));
    in->held_buttons = 0;
    in->dpy = tr_x11_open(in->display_id, &in->dead);
    if (!in->dpy) {
        fprintf(stderr, "[x11-input] cannot open X display; input disabled\n");
        return;
    }
    int ev, err, maj, min;
    in->xtest_ok = XTestQueryExtension(in->dpy, &ev, &err, &maj, &min) ? true : false;
    if (!in->xtest_ok) fprintf(stderr, "[x11-input] XTEST extension missing; input disabled\n");
    refresh_display_locked(in, true);
}

/* Call before every injection: false if there is nowhere to send input. */
static bool ready_locked(tr_input_t *in) {
    if (in->dpy && atomic_load(&in->dead)) disconnect_locked(in);
    if (!in->dpy || !in->xtest_ok) return false;
    atomic_store(&g_last_target_desktop, tr_x11_is_desktop_id(in->display_id));
    return true;
}

static double wheel_step_px(void) {
    static double step = 0.0;
    if (step <= 0.0) {
        const char *e = getenv("TAILREMOTE_X11_WHEEL_STEP");
        double v = e ? atof(e) : 0.0;
        step = (v >= 1.0 && v <= 1000.0) ? v : 60.0;
    }
    return step;
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    tr_input_t *in = (tr_input_t *)calloc(1, sizeof(*in));
    if (!in) return NULL;
    pthread_mutex_init(&in->lock, NULL);
    snprintf(in->display_id, sizeof(in->display_id), "%s", display_id ? display_id : "");
    connect_locked(in); /* on failure the object stays valid, so callers don't crash */
    if (display_id) atomic_store(&g_last_target_desktop, tr_x11_is_desktop_id(display_id));
    return in;
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

static void release_all_locked(tr_input_t *in) {
    if (!in->dpy || !in->xtest_ok || atomic_load(&in->dead)) return;
    for (unsigned k = 0; k < 256; k++) {
        if (bit_get(in->held_keys, k)) XTestFakeKeyEvent(in->dpy, k, False, CurrentTime);
    }
    memset(in->held_keys, 0, sizeof(in->held_keys));
    for (unsigned b = 1; b < 10; b++) {
        if (in->held_buttons & (1u << b)) XTestFakeButtonEvent(in->dpy, b, False, CurrentTime);
    }
    in->held_buttons = 0;
    XFlush(in->dpy);
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    bool other_server = tr_x11_is_desktop_id(display_id) != tr_x11_is_desktop_id(in->display_id);
    if (other_server) release_all_locked(in); /* no key may stay pressed on the old server */
    snprintf(in->display_id, sizeof(in->display_id), "%s", display_id ? display_id : "");
    if (other_server || !in->dpy || atomic_load(&in->dead)) connect_locked(in);
    else refresh_display_locked(in, true);
    atomic_store(&g_last_target_desktop, tr_x11_is_desktop_id(in->display_id));
    pthread_mutex_unlock(&in->lock);
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    release_all_locked(in);
    if (in->idle_inhibit) {
        atomic_fetch_sub(&g_idle_inhibit_count, 1);
        in->idle_inhibit = false;
    }
    disconnect_locked(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

void tr_input_mouse_move(tr_input_t *in, double norm_x, double norm_y) {
    if (!in || !isfinite(norm_x) || !isfinite(norm_y)) return;
    if (norm_x < 0.0) norm_x = 0.0;
    if (norm_x > 1.0) norm_x = 1.0;
    if (norm_y < 0.0) norm_y = 0.0;
    if (norm_y > 1.0) norm_y = 1.0;
    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        refresh_display_locked(in, false);
        int w = in->disp.width > 0 ? in->disp.width : 1;
        int h = in->disp.height > 0 ? in->disp.height : 1;
        int x = in->disp.x + (int)lround(norm_x * (double)(w - 1));
        int y = in->disp.y + (int)lround(norm_y * (double)(h - 1));
        /* screen -1 = current screen of the pointer; coordinates are root-relative. */
        XTestFakeMotionEvent(in->dpy, -1, x, y, CurrentTime);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

static unsigned dom_button_to_x(uint32_t idx) {
    switch (idx) {
    case 0: return 1; /* left */
    case 1: return 2; /* middle */
    case 2: return 3; /* right */
    case 3: return 8; /* back */
    case 4: return 9; /* forward */
    default: return 0;
    }
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (!in) return;
    unsigned b = dom_button_to_x(button_index);
    if (!b) return;
    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        bool held = (in->held_buttons & (1u << b)) != 0;
        if (down != held) {
            XTestFakeButtonEvent(in->dpy, b, down ? True : False, CurrentTime);
            if (down) in->held_buttons |= 1u << b;
            else in->held_buttons &= ~(1u << b);
            XFlush(in->dpy);
        }
    }
    pthread_mutex_unlock(&in->lock);
}

static void click_button_locked(tr_input_t *in, unsigned b, int count) {
    for (int i = 0; i < count; i++) {
        XTestFakeButtonEvent(in->dpy, b, True, CurrentTime);
        XTestFakeButtonEvent(in->dpy, b, False, CurrentTime);
    }
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) return;
    if (!isfinite(dx)) dx = 0.0;
    if (!isfinite(dy)) dy = 0.0;
    if (dx == 0.0 && dy == 0.0) return;
    if (dx < -10000.0) dx = -10000.0;
    if (dx > 10000.0) dx = 10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy > 10000.0) dy = 10000.0;
    const double step = wheel_step_px();
    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        /* Reset the accumulator when the direction flips so reversals feel immediate. */
        if ((dy > 0) != (in->wheel_acc_y > 0) && in->wheel_acc_y != 0.0) in->wheel_acc_y = 0.0;
        if ((dx > 0) != (in->wheel_acc_x > 0) && in->wheel_acc_x != 0.0) in->wheel_acc_x = 0.0;
        in->wheel_acc_y += dy;
        in->wheel_acc_x += dx;
        int ny = (int)(in->wheel_acc_y / step);
        int nx = (int)(in->wheel_acc_x / step);
        /* Small single deltas (precise touchpads) still produce one click eventually;
         * a big single delta below one step from a mouse notch should not be lost. */
        if (ny == 0 && fabs(dy) >= step * 0.5 && fabs(in->wheel_acc_y) >= step * 0.5)
            ny = dy > 0 ? 1 : -1;
        if (nx == 0 && fabs(dx) >= step * 0.5 && fabs(in->wheel_acc_x) >= step * 0.5)
            nx = dx > 0 ? 1 : -1;
        in->wheel_acc_y -= ny * step;
        in->wheel_acc_x -= nx * step;
        if (ny > 20) ny = 20;
        if (ny < -20) ny = -20;
        if (nx > 20) nx = 20;
        if (nx < -20) nx = -20;
        /* DOM deltaY > 0 = scroll down = X button 5. */
        if (ny > 0) click_button_locked(in, 5, ny);
        if (ny < 0) click_button_locked(in, 4, -ny);
        if (nx > 0) click_button_locked(in, 7, nx);
        if (nx < 0) click_button_locked(in, 6, -nx);
        if (nx || ny) XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    (void)mods; /* modifiers arrive as their own key events */
    if (!in) return;
    uint32_t ev = dom_code_to_evdev(dom_code);
    if (ev == 0 || ev + 8 > 255) return;
    unsigned kc = ev + 8;
    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        bool held = bit_get(in->held_keys, kc);
        if (down && held) {
            /* Browser auto-repeat: X autorepeats held XTest keys itself, ignore. */
        } else if (!down && !held) {
            /* Stray release (e.g. after release_all): ignore. */
        } else {
            XTestFakeKeyEvent(in->dpy, kc, down ? True : False, CurrentTime);
            bit_set(in->held_keys, kc, down);
            XFlush(in->dpy);
        }
    }
    pthread_mutex_unlock(&in->lock);
}

/* ---------- soft-keyboard text ----------
 *
 * Phones send composed text, not key codes. Each character is typed through a
 * keycode that has no symbols in the user's keymap ("scratch" keycode): it is
 * temporarily bound to the character's keysym (Latin-1 or Unicode 0x01000000+cp),
 * pressed, and unbound again after the chunk. This works whatever the current
 * layout is (us/ru/...) and for characters that are on no layout at all.
 * Space, Enter and Tab use their real keys.
 */

#define TR_SCRATCH_MAX 16

static int find_scratch_keycodes(Display *dpy, KeyCode *out, int max) {
    int min_kc = 0, max_kc = 0, per = 0;
    XDisplayKeycodes(dpy, &min_kc, &max_kc);
    KeySym *map = XGetKeyboardMapping(dpy, (KeyCode)min_kc, max_kc - min_kc + 1, &per);
    if (!map) return 0;
    int n = 0;
    /* Walk from the top: high keycodes are the least likely to be real keys. */
    for (int kc = max_kc; kc >= min_kc && n < max; kc--) {
        bool empty = true;
        for (int j = 0; j < per; j++) {
            if (map[(kc - min_kc) * per + j] != NoSymbol) { empty = false; break; }
        }
        if (empty) out[n++] = (KeyCode)kc;
    }
    XFree(map);
    return n;
}

static void bind_keycode(Display *dpy, KeyCode kc, KeySym ks) {
    KeySym syms[2] = {ks, ks}; /* same symbol with and without Shift */
    XChangeKeyboardMapping(dpy, kc, 2, syms, 1);
}

static size_t utf8_next(const unsigned char *s, uint32_t *cp) {
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F);
        return 2;
    }
    if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
        return 3;
    }
    if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
              ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
        return 4;
    }
    *cp = 0xFFFD; /* invalid byte: skip it */
    return 1;
}

static void tap_keycode_locked(tr_input_t *in, unsigned kc) {
    XTestFakeKeyEvent(in->dpy, kc, True, CurrentTime);
    XTestFakeKeyEvent(in->dpy, kc, False, CurrentTime);
}

static void sleep_ms(int ms) {
    struct timespec ts = {0, (long)ms * 1000000L};
    nanosleep(&ts, NULL);
}

void tr_input_type_text(tr_input_t *in, const char *utf8) {
    if (!in || !utf8 || !utf8[0]) return;
    pthread_mutex_lock(&in->lock);
    if (!ready_locked(in)) {
        pthread_mutex_unlock(&in->lock);
        return;
    }
    KeyCode pool[TR_SCRATCH_MAX];
    int pool_n = find_scratch_keycodes(in->dpy, pool, TR_SCRATCH_MAX);
    if (pool_n == 0) {
        fprintf(stderr, "[x11-input] no free keycode to type text; soft-keyboard text ignored\n");
        pthread_mutex_unlock(&in->lock);
        return;
    }
    KeySym bound[TR_SCRATCH_MAX] = {0};
    int used = 0;

    const unsigned char *p = (const unsigned char *)utf8;
    size_t count = 0;
    while (*p && count < 4096) {
        uint32_t cp = 0;
        p += utf8_next(p, &cp);
        count++;
        if (cp == 0xFFFD) continue;
        if (cp == '\n' || cp == '\r') { tap_keycode_locked(in, 28 + 8); continue; } /* Enter */
        if (cp == '\t') { tap_keycode_locked(in, 15 + 8); continue; }               /* Tab */
        if (cp == ' ') { tap_keycode_locked(in, 57 + 8); continue; }                /* Space */
        if (cp < 0x20 || cp == 0x7F) continue;

        KeySym ks = (cp >= 0x20 && cp <= 0xFF) ? (KeySym)cp : (KeySym)(0x01000000u | cp);
        int slot = -1;
        for (int i = 0; i < used; i++) {
            if (bound[i] == ks) { slot = i; break; }
        }
        if (slot < 0) {
            if (used == pool_n) {
                /* Pool exhausted: let clients consume pending keys, then recycle. */
                XSync(in->dpy, False);
                sleep_ms(40);
                for (int i = 0; i < used; i++) bind_keycode(in->dpy, pool[i], NoSymbol);
                used = 0;
            }
            slot = used++;
            bound[slot] = ks;
            bind_keycode(in->dpy, pool[slot], ks);
            XSync(in->dpy, False);
            sleep_ms(8); /* clients refresh their keymap on MappingNotify */
        }
        tap_keycode_locked(in, pool[slot]);
        XFlush(in->dpy);
    }
    XSync(in->dpy, False);
    if (used > 0) {
        sleep_ms(60); /* don't unbind before clients have looked up the last keys */
        for (int i = 0; i < used; i++) bind_keycode(in->dpy, pool[i], NoSymbol);
        XSync(in->dpy, False);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    release_all_locked(in);
    pthread_mutex_unlock(&in->lock);
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    if (active != in->idle_inhibit) {
        in->idle_inhibit = active;
        atomic_fetch_add(&g_idle_inhibit_count, active ? 1 : -1);
        if (active && in->dpy && !atomic_load(&in->dead)) {
            XResetScreenSaver(in->dpy);
            XFlush(in->dpy);
        }
    }
    pthread_mutex_unlock(&in->lock);
}
