/*
 * X11 screen capture backend for TailRemote (Xlib + MIT-SHM + XRandR + XDamage + XFixes).
 *
 * Implements the tr_capture.h contract without Wayland:
 *  - displays come from XRandR monitors (id = monitor/output name, e.g. "eDP-1");
 *  - frames are grabbed from the root window with XShmGetImage into a shared
 *    memory XImage and delivered as XRGB8888 shm frames;
 *  - XDamage tells us when the monitor rectangle changed, so idle desktops do
 *    not burn CPU/bandwidth; after changes stop, a short train of "settle"
 *    frames is re-emitted so the encoder can refine static detail (same idea as
 *    the Hyprland backend);
 *  - the cursor is composited in software from XFixesGetCursorImage when
 *    show_cursor is enabled.
 *
 * Headless/virtual outputs are a Hyprland feature and are not supported here.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_capture.h"
#include "tr_x11_common.h"
#include "tr_x11_desktop.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')

/* Scale of the TAILREMOTE monitor * 100: X11 has nowhere to store it. */
static atomic_int g_vdisp_scale = 100;

#define TR_SETTLE_STEPS 6
static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};
/* Re-send a frame at least this often even if nothing changed. */
#define TR_IDLE_REFRESH_US 1000000LL
/* How often to poke the X screensaver while a viewer keeps the idle inhibit active. */
#define TR_SCREENSAVER_POKE_US 20000000LL

struct tr_capture {
    char display_id[64];
    int target_fps;
    tr_frame_cb on_frame;
    void *userdata;

    pthread_t thread;
    bool thread_started;
    atomic_bool stop_req;
    atomic_bool settle_req;
    atomic_bool show_cursor;
};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static void sleep_us(int64_t us) {
    if (us <= 0) return;
    struct timespec ts = {(time_t)(us / 1000000LL), (long)((us % 1000000LL) * 1000LL)};
    nanosleep(&ts, NULL);
}

/* ---------- display enumeration ---------- */

static int crtc_refresh_hz(Display *dpy, XRRScreenResources *res, RRCrtc crtc_id) {
    if (!res || !crtc_id) return 60;
    XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, crtc_id);
    if (!ci) return 60;
    int hz = 60;
    for (int i = 0; i < res->nmode; i++) {
        const XRRModeInfo *m = &res->modes[i];
        if (m->id == ci->mode && m->hTotal && m->vTotal) {
            double r = (double)m->dotClock / ((double)m->hTotal * (double)m->vTotal);
            if (r > 1.0) hz = (int)(r + 0.5);
            break;
        }
    }
    XRRFreeCrtcInfo(ci);
    return hz;
}

int tr_x11_list_displays_dpy(Display *dpy, tr_display_t *out, int max_out) {
    if (!dpy || !out || max_out <= 0) return -1;
    Window root = DefaultRootWindow(dpy);
    int count = 0;
    int nmon = 0;
    XRRMonitorInfo *mons = XRRGetMonitors(dpy, root, True, &nmon);
    XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, root);
    if (mons && nmon > 0) {
        for (int i = 0; i < nmon && count < max_out; i++) {
            tr_display_t *d = &out[count];
            memset(d, 0, sizeof(*d));
            char *name = XGetAtomName(dpy, mons[i].name);
            snprintf(d->id, sizeof(d->id), "%s", name ? name : "X11");
            snprintf(d->name, sizeof(d->name), "%s", name ? name : "X11");
            if (name) XFree(name);
            d->x = mons[i].x;
            d->y = mons[i].y;
            d->width = mons[i].width;
            d->height = mons[i].height;
            d->scale = 1.0f;
            d->primary = mons[i].primary ? true : false;
            d->headless = strcmp(d->id, "TAILREMOTE") == 0;
            if (d->headless) d->scale = (float)atomic_load(&g_vdisp_scale) / 100.0f;
            d->primary = d->primary && !d->headless;
            d->refresh_hz = 60;
            if (res && mons[i].noutput > 0) {
                XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, mons[i].outputs[0]);
                if (oi) {
                    d->refresh_hz = crtc_refresh_hz(dpy, res, oi->crtc);
                    XRRFreeOutputInfo(oi);
                }
            }
            count++;
        }
    }
    if (res) XRRFreeScreenResources(res);
    if (mons) XRRFreeMonitors(mons);
    if (count == 0) {
        /* No RandR monitors (e.g. Xvfb): expose the whole root window. */
        tr_display_t *d = &out[0];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "screen0");
        snprintf(d->name, sizeof(d->name), "X11 Screen");
        d->width = DisplayWidth(dpy, DefaultScreen(dpy));
        d->height = DisplayHeight(dpy, DefaultScreen(dpy));
        d->refresh_hz = 60;
        d->scale = 1.0f;
        d->primary = true;
        count = 1;
    }
    bool any_primary = false;
    for (int i = 0; i < count; i++) any_primary |= out[i].primary;
    int first_real = 0;
    while (first_real < count - 1 && out[first_real].headless) first_real++;
    if (!any_primary) out[first_real].primary = true;
    return count;
}

bool tr_x11_resolve_display(Display *dpy, const char *display_id, tr_display_t *out) {
    /* Never fall back from the desktop to the user's own screen. */
    if (tr_x11_is_desktop_id(display_id)) return tr_x11_desktop_geometry(dpy, out);
    tr_display_t list[16];
    int n = tr_x11_list_displays_dpy(dpy, list, 16);
    if (n <= 0) return false;
    int pick = -1;
    if (display_id && display_id[0]) {
        for (int i = 0; i < n; i++) {
            if (strcmp(list[i].id, display_id) == 0) { pick = i; break; }
        }
    }
    if (pick < 0) {
        for (int i = 0; i < n; i++) {
            if (list[i].primary) { pick = i; break; }
        }
    }
    if (pick < 0) pick = 0;
    *out = list[pick];
    return true;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    int n = -1;
    Display *dpy = tr_x11_open(NULL, NULL);
    if (dpy) {
        n = tr_x11_list_displays_dpy(dpy, out, max_out);
        XCloseDisplay(dpy);
    }
    int have = n > 0 ? n : 0;
    if (tr_x11_desktop_enabled() && have < max_out) {
        dpy = tr_x11_open(TR_X11_DESKTOP_ID, NULL);
        if (dpy) {
            if (tr_x11_desktop_geometry(dpy, &out[have])) n = have + 1;
            XCloseDisplay(dpy);
        }
    }
    return n;
}

/* ---------- virtual display ----------
 *
 * X11 has no headless outputs without driver configuration, so a "virtual
 * display" is a RandR 1.5 monitor named TAILREMOTE placed to the right of the
 * real monitors, on a temporarily enlarged screen framebuffer. Window managers
 * that use RandR monitors (i3 >= 4.18, most modern WMs) treat it as a separate
 * monitor. Nothing is scanned out there; capture reads the root window region.
 * Removing it deletes the monitor and shrinks the framebuffer back to the
 * bounding box of the real monitors. Nothing persists across X restarts.
 */

#define TR_VDISP_NAME "TAILREMOTE"

static bool is_vdisp_name(const char *n) {
    return n && (strcmp(n, TR_VDISP_NAME) == 0 || strcmp(n, "virtual") == 0);
}

/* Bounding box of all RandR monitors except ours. */
static void real_monitor_extent(Display *dpy, int *out_w, int *out_h) {
    int nmon = 0, w = 0, h = 0;
    XRRMonitorInfo *mons = XRRGetMonitors(dpy, DefaultRootWindow(dpy), True, &nmon);
    for (int i = 0; mons && i < nmon; i++) {
        char *name = XGetAtomName(dpy, mons[i].name);
        bool ours = name && strcmp(name, TR_VDISP_NAME) == 0;
        if (name) XFree(name);
        if (ours) continue;
        if (mons[i].x + mons[i].width > w) w = mons[i].x + mons[i].width;
        if (mons[i].y + mons[i].height > h) h = mons[i].y + mons[i].height;
    }
    if (mons) XRRFreeMonitors(mons);
    if (w <= 0 || h <= 0) {
        w = DisplayWidth(dpy, DefaultScreen(dpy));
        h = DisplayHeight(dpy, DefaultScreen(dpy));
    }
    *out_w = w;
    *out_h = h;
}

static bool vdisp_exists(Display *dpy) {
    int nmon = 0;
    bool found = false;
    XRRMonitorInfo *mons = XRRGetMonitors(dpy, DefaultRootWindow(dpy), False, &nmon);
    for (int i = 0; mons && i < nmon && !found; i++) {
        char *name = XGetAtomName(dpy, mons[i].name);
        found = name && strcmp(name, TR_VDISP_NAME) == 0;
        if (name) XFree(name);
    }
    if (mons) XRRFreeMonitors(mons);
    return found;
}

static void set_screen_size(Display *dpy, int w, int h) {
    int scr = DefaultScreen(dpy);
    int cur_w = DisplayWidth(dpy, scr), cur_h = DisplayHeight(dpy, scr);
    if (w == cur_w && h == cur_h) return;
    /* Keep the current DPI. */
    double mm_per_px_x = (double)DisplayWidthMM(dpy, scr) / (cur_w > 0 ? cur_w : 1);
    double mm_per_px_y = (double)DisplayHeightMM(dpy, scr) / (cur_h > 0 ? cur_h : 1);
    if (mm_per_px_x <= 0) mm_per_px_x = 25.4 / 96.0;
    if (mm_per_px_y <= 0) mm_per_px_y = 25.4 / 96.0;
    XRRSetScreenSize(dpy, DefaultRootWindow(dpy), w, h,
                     (int)(w * mm_per_px_x + 0.5), (int)(h * mm_per_px_y + 0.5));
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    (void)fps; /* the refresh rate is our capture rate */
    if (out_name && out_cap) out_name[0] = '\0';
    if (tr_x11_desktop_enabled()) {
        if (tr_x11_desktop_ensure(width, height, scale) != 0) return -1;
        if (out_name && out_cap) snprintf(out_name, out_cap, "%s", TR_X11_DESKTOP_ID);
        return 0;
    }
    if (width < 320 || height < 200 || width > 7680 || height > 4320) return -1;
    if (getenv("TAILREMOTE_X11_NO_VIRTUAL")) return -1;
    Display *dpy = tr_x11_open(NULL, NULL);
    if (!dpy) return -1;
    Window root = DefaultRootWindow(dpy);
    int smin_w, smin_h, smax_w, smax_h;
    XRRGetScreenSizeRange(dpy, root, &smin_w, &smin_h, &smax_w, &smax_h);

    XGrabServer(dpy); /* make delete+resize+create one step for other clients */
    XSync(dpy, False);
    unsigned errs = tr_x11_error_count();

    Atom name_atom = XInternAtom(dpy, TR_VDISP_NAME, False);
    if (vdisp_exists(dpy)) XRRDeleteMonitor(dpy, root, name_atom);
    int base_w, base_h;
    real_monitor_extent(dpy, &base_w, &base_h);
    int fb_w = base_w + width;
    int fb_h = base_h > height ? base_h : height;
    int rc = -1;
    if (fb_w <= smax_w && fb_h <= smax_h) {
        set_screen_size(dpy, fb_w, fb_h);
        XRRMonitorInfo *mi = XRRAllocateMonitor(dpy, 0);
        if (mi) {
            int scr = DefaultScreen(dpy);
            mi->name = name_atom;
            mi->primary = False;
            mi->automatic = False;
            mi->x = base_w;
            mi->y = 0;
            mi->width = width;
            mi->height = height;
            mi->mwidth = (int)((double)width * DisplayWidthMM(dpy, scr) / DisplayWidth(dpy, scr) + 0.5);
            mi->mheight = (int)((double)height * DisplayHeightMM(dpy, scr) / DisplayHeight(dpy, scr) + 0.5);
            XRRSetMonitor(dpy, root, mi);
            XRRFreeMonitors(mi);
            XSync(dpy, False);
            rc = tr_x11_error_count() != errs ? -1 : 0;
        }
        if (rc != 0) set_screen_size(dpy, base_w, base_h); /* roll back */
    } else {
        fprintf(stderr, "[x11-vdisp] %dx%d does not fit max screen %dx%d\n", fb_w, fb_h, smax_w, smax_h);
    }
    XSync(dpy, False);
    XUngrabServer(dpy);
    XSync(dpy, False);
    XCloseDisplay(dpy);
    if (rc == 0) {
        atomic_store(&g_vdisp_scale, scale >= 1.0f && scale <= 4.0f ? (int)(scale * 100.0f + 0.5f) : 100);
        if (out_name && out_cap) snprintf(out_name, out_cap, "%s", TR_VDISP_NAME);
        fprintf(stderr, "[x11-vdisp] created %s %dx%d at +%d+0 (screen %dx%d)\n",
                TR_VDISP_NAME, width, height, base_w, fb_w, fb_h);
    }
    return rc;
}

int tr_capture_remove_headless(const char *name) {
    /* The host calls this when the last viewer leaves. The independent desktop keeps
     * running with its programs; only tr_x11_desktop_stop() closes it. */
    if (tr_x11_desktop_enabled() && name && strcmp(name, TR_X11_DESKTOP_ID) == 0) return 0;
    if (name && name[0] && !is_vdisp_name(name)) return -1;
    Display *dpy = tr_x11_open(NULL, NULL);
    if (!dpy) return -1;
    int rc = -1;
    if (vdisp_exists(dpy)) {
        Window root = DefaultRootWindow(dpy);
        XGrabServer(dpy);
        XRRDeleteMonitor(dpy, root, XInternAtom(dpy, TR_VDISP_NAME, False));
        int base_w, base_h;
        real_monitor_extent(dpy, &base_w, &base_h);
        set_screen_size(dpy, base_w, base_h);
        XUngrabServer(dpy);
        XSync(dpy, False);
        fprintf(stderr, "[x11-vdisp] removed %s, screen back to %dx%d\n", TR_VDISP_NAME, base_w, base_h);
        rc = 0;
    }
    XCloseDisplay(dpy);
    return rc;
}

/* ---------- cursor compositing ---------- */

static void blend_cursor(Display *dpy, uint8_t *pixels, uint32_t stride,
                         int mon_x, int mon_y, int w, int h) {
    XFixesCursorImage *ci = XFixesGetCursorImage(dpy);
    if (!ci) return;
    int cx = ci->x - ci->xhot - mon_x;
    int cy = ci->y - ci->yhot - mon_y;
    for (int y = 0; y < ci->height; y++) {
        int py = cy + y;
        if (py < 0 || py >= h) continue;
        uint32_t *row = (uint32_t *)(pixels + (size_t)py * stride);
        for (int x = 0; x < ci->width; x++) {
            int px = cx + x;
            if (px < 0 || px >= w) continue;
            /* XFixes pixels are premultiplied ARGB stored in unsigned long. */
            uint32_t s = (uint32_t)ci->pixels[(size_t)y * ci->width + x];
            uint32_t a = s >> 24;
            if (a == 0) continue;
            if (a == 255) { row[px] = s; continue; }
            uint32_t d = row[px];
            uint32_t inv = 255u - a;
            uint32_t r = ((s >> 16) & 0xff) + (((d >> 16) & 0xff) * inv) / 255u;
            uint32_t g = ((s >> 8) & 0xff) + (((d >> 8) & 0xff) * inv) / 255u;
            uint32_t b = (s & 0xff) + ((d & 0xff) * inv) / 255u;
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            row[px] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
    }
    XFree(ci);
}

/* ---------- capture thread ---------- */

typedef struct {
    Display *dpy;
    Window root;
    XImage *img;
    XShmSegmentInfo shm;
    bool shm_attached;
    uint8_t *frame;      /* copy handed to the encoder (cursor composited here) */
    size_t frame_size;
    int damage_event_base;
    Damage damage;
    bool have_damage;
    bool have_xfixes;
    tr_display_t disp;
    atomic_bool dead;    /* the X server went away */
} x11cap_t;

static void x11cap_release_image(x11cap_t *x) {
    if (x->shm_attached) {
        XShmDetach(x->dpy, &x->shm);
        XSync(x->dpy, False);
        x->shm_attached = false;
    }
    if (x->img) {
        x->img->data = NULL;
        XDestroyImage(x->img);
        x->img = NULL;
    }
    if (x->shm.shmaddr && x->shm.shmaddr != (char *)-1) {
        shmdt(x->shm.shmaddr);
    }
    x->shm.shmaddr = NULL;
    x->shm.shmid = -1;
}

static bool x11cap_alloc_image(x11cap_t *x) {
    x11cap_release_image(x);
    int scr = DefaultScreen(x->dpy);
    x->img = XShmCreateImage(x->dpy, DefaultVisual(x->dpy, scr), (unsigned)DefaultDepth(x->dpy, scr),
                             ZPixmap, NULL, &x->shm, (unsigned)x->disp.width, (unsigned)x->disp.height);
    if (!x->img) return false;
    if (x->img->bits_per_pixel != 32) {
        fprintf(stderr, "[x11-capture] unsupported %d bpp root visual (need 32)\n", x->img->bits_per_pixel);
        XDestroyImage(x->img);
        x->img = NULL;
        return false;
    }
    x->shm.shmid = shmget(IPC_PRIVATE, (size_t)x->img->bytes_per_line * (size_t)x->img->height,
                          IPC_CREAT | 0600);
    if (x->shm.shmid < 0) { x11cap_release_image(x); return false; }
    x->shm.shmaddr = x->img->data = (char *)shmat(x->shm.shmid, NULL, 0);
    if (x->shm.shmaddr == (char *)-1) {
        shmctl(x->shm.shmid, IPC_RMID, NULL);
        x->img->data = NULL;
        x11cap_release_image(x);
        return false;
    }
    x->shm.readOnly = False;
    unsigned errs = tr_x11_error_count();
    bool attached = XShmAttach(x->dpy, &x->shm) != 0;
    XSync(x->dpy, False);
    if (!attached || errs != tr_x11_error_count()) {
        shmctl(x->shm.shmid, IPC_RMID, NULL);
        x11cap_release_image(x);
        return false;
    }
    /* Mark for deletion once the server has attached: freed when both sides detach. */
    shmctl(x->shm.shmid, IPC_RMID, NULL);
    x->shm_attached = true;

    size_t need = (size_t)x->img->bytes_per_line * (size_t)x->img->height;
    if (x->frame_size < need) {
        uint8_t *nb = (uint8_t *)realloc(x->frame, need);
        if (!nb) return false;
        x->frame = nb;
        x->frame_size = need;
    }
    return true;
}

static bool x11cap_open(x11cap_t *x, const char *display_id) {
    memset(x, 0, sizeof(*x));
    x->shm.shmid = -1;
    x->dpy = tr_x11_open(display_id, &x->dead);
    if (!x->dpy) {
        fprintf(stderr, "[x11-capture] cannot open X display (DISPLAY=%s)\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "unset");
        return false;
    }
    if (!XShmQueryExtension(x->dpy)) {
        fprintf(stderr, "[x11-capture] MIT-SHM extension not available\n");
        return false;
    }
    x->root = DefaultRootWindow(x->dpy);
    if (!tr_x11_resolve_display(x->dpy, display_id, &x->disp)) return false;

    int ev = 0, err = 0;
    if (getenv("TAILREMOTE_X11_NO_DAMAGE") == NULL && XDamageQueryExtension(x->dpy, &ev, &err)) {
        x->damage_event_base = ev;
        x->damage = XDamageCreate(x->dpy, x->root, XDamageReportNonEmpty);
        x->have_damage = x->damage != 0;
    }
    x->have_xfixes = XFixesQueryExtension(x->dpy, &ev, &err) ? true : false;
    return x11cap_alloc_image(x);
}

static void x11cap_close(x11cap_t *x) {
    if (x->dpy) {
        x11cap_release_image(x);
        if (x->have_damage) XDamageDestroy(x->dpy, x->damage);
        XCloseDisplay(x->dpy);
    }
    free(x->frame);
    memset(x, 0, sizeof(*x));
}

/* Drain damage events; returns true if the monitor rectangle was touched. */
static bool x11cap_poll_damage(x11cap_t *x) {
    if (!x->have_damage) return true;
    bool dirty = false;
    bool any = false;
    while (XPending(x->dpy) > 0) {
        XEvent e;
        XNextEvent(x->dpy, &e);
        if (e.type == x->damage_event_base + XDamageNotify) {
            any = true;
            const XDamageNotifyEvent *de = (const XDamageNotifyEvent *)&e;
            const XRectangle *a = &de->area;
            if (a->x < x->disp.x + x->disp.width && a->x + a->width > x->disp.x &&
                a->y < x->disp.y + x->disp.height && a->y + a->height > x->disp.y) {
                dirty = true;
            }
        }
    }
    if (any) XDamageSubtract(x->dpy, x->damage, None, None);
    return dirty;
}

static void emit(tr_capture_t *cap, x11cap_t *x, bool is_settle) {
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = (uint32_t)x->img->width;
    f.height = (uint32_t)x->img->height;
    f.stride = (uint32_t)x->img->bytes_per_line;
    f.drm_format = TR_DRM_FORMAT_XRGB8888;
    f.dmabuf_fd = -1;
    f.shm_data = x->frame;
    f.shm_size = (size_t)f.stride * f.height;
    f.pts_us = mono_us();
    f.is_dmabuf = false;
    f.is_settle = is_settle;
    cap->on_frame(&f, cap->userdata);
}

static void *capture_thread_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    x11cap_t x;
    if (!x11cap_open(&x, cap->display_id)) {
        x11cap_close(&x);
        return NULL;
    }
    fprintf(stderr, "[x11-capture] capturing %s %dx%d+%d+%d @%dfps (damage=%s)\n",
            x.disp.id, x.disp.width, x.disp.height, x.disp.x, x.disp.y,
            cap->target_fps, x.have_damage ? "yes" : "no");

    const int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    const int64_t interval = 1000000LL / fps;
    int64_t next_tick = mono_us();
    int64_t last_emit = 0;
    int64_t last_poke = 0;
    int64_t last_geom_check = mono_us();
    int settle_remaining = 0;
    bool have_frame = false;
    int last_cx = -1, last_cy = -1;

    while (!atomic_load(&cap->stop_req) && !atomic_load(&x.dead)) {
        int64_t now = mono_us();
        if (next_tick > now) {
            sleep_us(next_tick - now);
            now = mono_us();
        }
        next_tick += interval;
        if (next_tick < now - interval) next_tick = now + interval; /* fell behind: resync */

        /* Re-read monitor geometry every 2 s (xrandr changes, resolution switch). */
        if (now - last_geom_check > 2000000LL) {
            last_geom_check = now;
            tr_display_t nd;
            if (tr_x11_resolve_display(x.dpy, cap->display_id, &nd) &&
                (nd.width != x.disp.width || nd.height != x.disp.height ||
                 nd.x != x.disp.x || nd.y != x.disp.y)) {
                x.disp = nd;
                if (!x11cap_alloc_image(&x)) break;
                have_frame = false;
            }
        }

        bool dirty = x11cap_poll_damage(&x);
        bool show_cursor = atomic_load(&cap->show_cursor);
        if (show_cursor && x.have_xfixes) {
            Window rr, cr; int rx, ry, wx, wy; unsigned int mask;
            if (XQueryPointer(x.dpy, x.root, &rr, &cr, &rx, &ry, &wx, &wy, &mask)) {
                if (rx != last_cx || ry != last_cy) {
                    last_cx = rx; last_cy = ry;
                    dirty = true;
                }
            }
        }
        if (atomic_exchange(&cap->settle_req, false)) dirty = true;
        if (!have_frame || now - last_emit > TR_IDLE_REFRESH_US) dirty = true;

        if (tr_x11_idle_inhibit_active() && now - last_poke > TR_SCREENSAVER_POKE_US) {
            last_poke = now;
            XResetScreenSaver(x.dpy);
            XFlush(x.dpy);
        }

        if (dirty) {
            if (!XShmGetImage(x.dpy, x.root, x.img, x.disp.x, x.disp.y, AllPlanes)) {
                /* Usually the screen shrank just now: read the geometry again. */
                last_geom_check = 0;
                sleep_us(50000);
                continue;
            }
            size_t sz = (size_t)x.img->bytes_per_line * (size_t)x.img->height;
            memcpy(x.frame, x.img->data, sz);
            if (show_cursor && x.have_xfixes) {
                blend_cursor(x.dpy, x.frame, (uint32_t)x.img->bytes_per_line,
                             x.disp.x, x.disp.y, x.img->width, x.img->height);
            }
            emit(cap, &x, false);
            have_frame = true;
            last_emit = mono_us();
            settle_remaining = TR_SETTLE_STEPS;
            continue;
        }

        if (settle_remaining > 0 && have_frame) {
            int idx = TR_SETTLE_STEPS - settle_remaining;
            if (now >= last_emit + (int64_t)k_settle_intervals_ms[idx] * 1000LL) {
                emit(cap, &x, true);
                last_emit = mono_us();
                settle_remaining--;
            }
        }
    }
    x11cap_close(&x);
    return NULL;
}

/* ---------- public API ---------- */

tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) return NULL;
    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) return NULL;
    snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id ? display_id : "");
    cap->target_fps = target_fps > 0 ? target_fps : 60;
    if (cap->target_fps > 240) cap->target_fps = 240;
    cap->on_frame = on_frame;
    cap->userdata = userdata;
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->show_cursor, true);
    return cap;
}

int tr_capture_start(tr_capture_t *cap) {
    if (!cap) return -1;
    if (cap->thread_started) return 0;
    /* Fail fast (and synchronously) if X is not reachable. */
    Display *probe = tr_x11_open(cap->display_id, NULL);
    if (!probe) return -1;
    XCloseDisplay(probe);
    atomic_store(&cap->stop_req, false);
    if (pthread_create(&cap->thread, NULL, capture_thread_main, cap) != 0) return -1;
    cap->thread_started = true;
    return 0;
}

void tr_capture_stop(tr_capture_t *cap) {
    if (!cap || !cap->thread_started) return;
    atomic_store(&cap->stop_req, true);
    pthread_join(cap->thread, NULL);
    cap->thread_started = false;
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    if (cap) atomic_store(&cap->show_cursor, show);
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    (void)cap; /* X11 backend only produces shm frames */
}

void tr_capture_request_settle(tr_capture_t *cap) {
    if (cap) atomic_store(&cap->settle_req, true);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) return;
    tr_capture_stop(cap);
    free(cap);
}
