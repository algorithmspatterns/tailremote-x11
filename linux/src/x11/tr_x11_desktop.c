/*
 * Independent desktop for the X11 backend (TigerVNC's Xvnc + i3).
 *
 * The host runs `tailremote desktop session W H SCALE` as the user unit
 * tailremote-desktop.service. That process starts Xvnc on a free display, lets only
 * the current user connect, copies the keyboard layout of the main session, and runs
 * i3 with a copy of the user's config that has no autostart lines. It is a separate
 * unit, so the desktop and its programs survive a restart of the host.
 *
 * Xvnc insists on a VNC listener: it gets a Unix socket in a private directory, and
 * no TCP port. TailRemote does not use VNC; it captures the server as any X display.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_x11_desktop.h"
#include "tr_proc.h"
#include "tr_x11_common.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xrandr.h>

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TR_DESKTOP_PROP "_TAILREMOTE_DESKTOP" /* on the root window; value = scale * 100 */
#define TR_MODE_PREFIX "tailremote-"

/* ---------- X connections ---------- */

static _Thread_local unsigned t_x_errors;
static pthread_once_t g_x_once = PTHREAD_ONCE_INIT;
static atomic_bool g_enabled;

static int on_x_error(Display *dpy, XErrorEvent *ev) {
    (void)dpy; (void)ev;
    t_x_errors++;
    return 0;
}

static void on_x_dead(Display *dpy, void *flag) {
    (void)dpy;
    if (flag) atomic_store((atomic_bool *)flag, true);
}

static int on_x_io_error(Display *dpy) {
    (void)dpy;
    return 0;
}

static void x_init_once(void) {
    XInitThreads();
    /* A lost connection calls this handler and then the per-display exit handler. The
     * default versions of both call exit(), so both must be replaced. */
    XSetIOErrorHandler(on_x_io_error);
    /* The default handler calls exit(): a monitor that shrinks during a grab must not
     * end the host. Callers check tr_x11_error_count() or the call's result. */
    XSetErrorHandler(on_x_error);
}

unsigned tr_x11_error_count(void) { return t_x_errors; }

static Display *open_named(const char *name, atomic_bool *dead) {
    pthread_once(&g_x_once, x_init_once);
    Display *dpy = XOpenDisplay(name);
    if (dpy) XSetIOErrorExitHandler(dpy, on_x_dead, dead);
    return dpy;
}

Display *tr_x11_open(const char *display_id, atomic_bool *dead) {
    if (dead) atomic_store(dead, false);
    if (tr_x11_is_desktop_id(display_id)) {
        char name[32];
        return tr_x11_desktop_display(name, sizeof(name)) ? open_named(name, dead) : NULL;
    }
    return open_named(NULL, dead);
}

/* ---------- mode and state ---------- */

void tr_x11_desktop_enable(bool on) { atomic_store(&g_enabled, on); }
bool tr_x11_desktop_enabled(void) { return atomic_load(&g_enabled); }

bool tr_x11_is_desktop_id(const char *display_id) {
    return display_id && strcmp(display_id, TR_X11_DESKTOP_ID) == 0 && tr_x11_desktop_enabled();
}

static bool state_path(char *out, size_t cap, const char *file) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    int n = (rt && rt[0])
        ? snprintf(out, cap, "%s/tailremote-desktop%s%s", rt, file ? "/" : "", file ? file : "")
        : snprintf(out, cap, "/run/user/%u/tailremote-desktop%s%s", (unsigned)getuid(),
                   file ? "/" : "", file ? file : "");
    return n > 0 && (size_t)n < cap;
}

/* Scale * 100 from the marker property, or 0 if this is not our server. */
static long read_marker(Display *dpy) {
    Atom type; int fmt; unsigned long n = 0, left; unsigned char *data = NULL;
    long v = 0;
    if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), XInternAtom(dpy, TR_DESKTOP_PROP, False), 0, 1,
                           False, XA_CARDINAL, &type, &fmt, &n, &left, &data) == Success &&
        data && n == 1 && fmt == 32) {
        v = *(long *)(void *)data;
    }
    if (data) XFree(data);
    return v;
}

bool tr_x11_desktop_display(char *out, size_t cap) {
    char path[PATH_MAX], name[32] = {0};
    if (!state_path(path, sizeof(path), "display")) return false;
    FILE *fp = fopen(path, "re");
    if (!fp) return false;
    bool ok = fgets(name, sizeof(name), fp) != NULL;
    fclose(fp);
    name[strcspn(name, "\n")] = '\0';
    if (!ok || name[0] != ':') return false;
    /* A stale file may name a number that another X server uses now. */
    Display *dpy = open_named(name, NULL);
    if (!dpy) return false;
    ok = read_marker(dpy) > 0;
    XCloseDisplay(dpy);
    if (ok) snprintf(out, cap, "%s", name);
    return ok;
}

bool tr_x11_desktop_geometry(Display *dpy, tr_display_t *out) {
    Window r; int x, y; unsigned w = 0, h = 0, b, d;
    /* Ask the server: DisplayWidth() is only the size at connection time. */
    if (!XGetGeometry(dpy, DefaultRootWindow(dpy), &r, &x, &y, &w, &h, &b, &d) || !w || !h) return false;
    memset(out, 0, sizeof(*out));
    snprintf(out->id, sizeof(out->id), "%s", TR_X11_DESKTOP_ID);
    snprintf(out->name, sizeof(out->name), "Desktop");
    out->width = (int32_t)w;
    out->height = (int32_t)h;
    out->refresh_hz = 60;
    long s = read_marker(dpy);
    out->scale = s > 0 ? (float)s / 100.0f : 1.0f;
    out->headless = true;
    return true;
}

/* ---------- resize ---------- */

/* Programs read Xft.dpi when they start, so a HiDPI viewer gets readable text. */
static void set_scale(Display *dpy, float scale) {
    Window root = DefaultRootWindow(dpy);
    char res[64];
    int n = snprintf(res, sizeof(res), "Xft.dpi:\t%d\n", (int)(96.0f * scale + 0.5f));
    XChangeProperty(dpy, root, XA_RESOURCE_MANAGER, XA_STRING, 8, PropModeReplace,
                    (unsigned char *)res, n);
    long v = (long)(scale * 100.0f + 0.5f);
    XChangeProperty(dpy, root, XInternAtom(dpy, TR_DESKTOP_PROP, False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&v, 1);
}

static int resize_desktop(Display *dpy, int w, int h, float scale) {
    Window root = DefaultRootWindow(dpy);
    tr_display_t cur;
    if (!tr_x11_desktop_geometry(dpy, &cur)) return -1;
    if ((int)(cur.scale * 100) != (int)(scale * 100)) set_scale(dpy, scale);
    if (cur.width == w && cur.height == h) { XSync(dpy, False); return 0; }

    XRRScreenResources *res = XRRGetScreenResources(dpy, root);
    if (!res || res->noutput < 1 || res->ncrtc < 1) {
        if (res) XRRFreeScreenResources(res);
        return -1;
    }
    RROutput out = res->outputs[0];
    RRCrtc crtc = res->crtcs[0];
    char name[48];
    snprintf(name, sizeof(name), TR_MODE_PREFIX "%dx%d", w, h);
    RRMode mode = None;
    for (int i = 0; i < res->nmode; i++) {
        if (strcmp(res->modes[i].name, name) == 0) mode = res->modes[i].id;
    }
    if (mode == None) {
        XRRModeInfo mi;
        memset(&mi, 0, sizeof(mi));
        mi.width = mi.hSyncStart = mi.hSyncEnd = mi.hTotal = (unsigned)w;
        mi.height = mi.vSyncStart = mi.vSyncEnd = mi.vTotal = (unsigned)h;
        mi.dotClock = (unsigned long)w * (unsigned long)h * 60ul;
        mi.name = name;
        mi.nameLength = (unsigned)strlen(name);
        mode = XRRCreateMode(dpy, root, &mi);
        if (mode != None) XRRAddOutputMode(dpy, out, mode);
        XSync(dpy, False);
    }
    int rc = -1;
    if (mode != None) {
        /* One step for other clients; the CRTC must be off while the screen changes size. */
        unsigned errs = tr_x11_error_count();
        XGrabServer(dpy);
        XRRSetCrtcConfig(dpy, res, crtc, CurrentTime, 0, 0, None, RR_Rotate_0, NULL, 0);
        double mm = 25.4 / (96.0 * (scale > 0 ? scale : 1.0f));
        XRRSetScreenSize(dpy, root, w, h, (int)(w * mm + 0.5), (int)(h * mm + 0.5));
        Status st = XRRSetCrtcConfig(dpy, res, crtc, CurrentTime, 0, 0, mode, RR_Rotate_0, &out, 1);
        XUngrabServer(dpy);
        XSync(dpy, False);
        tr_display_t now;
        rc = (st == RRSetConfigSuccess && errs == tr_x11_error_count() &&
              tr_x11_desktop_geometry(dpy, &now) && now.width == w && now.height == h) ? 0 : -1;
    }
    /* Every viewer size adds a mode: drop the unused ones. */
    for (int i = 0; rc == 0 && i < res->nmode; i++) {
        if (res->modes[i].id != mode &&
            strncmp(res->modes[i].name, TR_MODE_PREFIX, strlen(TR_MODE_PREFIX)) == 0) {
            XRRDeleteOutputMode(dpy, out, res->modes[i].id);
            XRRDestroyMode(dpy, res->modes[i].id);
        }
    }
    XRRFreeScreenResources(res);
    XSync(dpy, False);
    return rc;
}

/* ---------- start / stop (host side) ---------- */

static int run_quiet(const char *const *argv, int timeout_ms) {
    char *out = NULL;
    size_t len = 0;
    int code = -1;
    int rc = tr_proc_capture(argv, timeout_ms, 65536, true, &out, &len, &code);
    if (rc == 0 && code != 0 && out && len) fprintf(stderr, "[x11-desktop] %s: %s", argv[0], out);
    free(out);
    return rc == 0 && code == 0 ? 0 : -1;
}

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static Display *open_desktop(void) {
    char name[32];
    return tr_x11_desktop_display(name, sizeof(name)) ? open_named(name, NULL) : NULL;
}

int tr_x11_desktop_ensure(int width, int height, float scale) {
    if (width < 320 || height < 200 || width > 7680 || height > 4320) return -1;
    if (!(scale >= 1.0f && scale <= 4.0f)) scale = 1.0f;
    Display *dpy = open_desktop();
    if (!dpy) {
        if (!tr_proc_find_in_path("Xvnc")) {
            fprintf(stderr, "[x11-desktop] Xvnc not found: install tigervnc\n");
            return -1;
        }
        char self[PATH_MAX], w[16], h[16], s[16];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0) return -1;
        self[n] = '\0';
        snprintf(w, sizeof(w), "%d", width);
        snprintf(h, sizeof(h), "%d", height);
        snprintf(s, sizeof(s), "%d", (int)(scale * 100.0f + 0.5f));
        const char *argv[] = {"systemd-run", "--user", "--quiet", "--collect",
                              "--unit=" TR_X11_DESKTOP_UNIT, "--description=TailRemote independent desktop",
                              self, "desktop", "session", w, h, s, NULL};
        if (run_quiet(argv, 10000) != 0) return -1;
        for (int i = 0; i < 100 && !dpy; i++) {
            nap_ms(100);
            dpy = open_desktop();
        }
        if (!dpy) {
            fprintf(stderr, "[x11-desktop] did not start; see: journalctl --user -u " TR_X11_DESKTOP_UNIT "\n");
            return -1;
        }
    }
    int rc = resize_desktop(dpy, width, height, scale);
    XCloseDisplay(dpy);
    fprintf(stderr, "[x11-desktop] %s %dx%d scale %.2f\n", rc == 0 ? "ready" : "resize failed",
            width, height, (double)scale);
    return rc;
}

int tr_x11_desktop_stop(void) {
    char name[32];
    if (!tr_x11_desktop_display(name, sizeof(name))) return -1;
    const char *argv[] = {"systemctl", "--user", "stop", TR_X11_DESKTOP_UNIT ".service", NULL};
    return run_quiet(argv, 20000);
}

/* ---------- session process (inside tailremote-desktop.service) ---------- */

static volatile sig_atomic_t g_quit;
static void on_quit(int sig) { (void)sig; g_quit = 1; }

static bool write_xauth(const char *path, unsigned char cookie[16]) {
    static const char proto[] = "MIT-MAGIC-COOKIE-1";
    if (getrandom(cookie, 16, 0) != 16) return false;
    unsigned char b[64];
    size_t n = 0;
    b[n++] = 0xff; b[n++] = 0xff;            /* FamilyWild */
    b[n++] = 0; b[n++] = 0;                  /* address */
    b[n++] = 0; b[n++] = 0;                  /* display number */
    b[n++] = 0; b[n++] = sizeof(proto) - 1;
    memcpy(b + n, proto, sizeof(proto) - 1); n += sizeof(proto) - 1;
    b[n++] = 0; b[n++] = 16;
    memcpy(b + n, cookie, 16); n += 16;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, b, n) == (ssize_t)n;
    close(fd);
    return ok;
}

static void child_signals(void) {
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
}

static pid_t start_xvnc(const char *auth, const char *sock, int w, int h, char *disp, size_t cap) {
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        child_signals();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        int fd = fcntl(p[1], F_DUPFD, 10); /* without CLOEXEC */
        char fds[16], geo[32];
        snprintf(fds, sizeof(fds), "%d", fd);
        snprintf(geo, sizeof(geo), "%dx%d", w, h);
        execlp("Xvnc", "Xvnc", "-displayfd", fds, "-geometry", geo, "-depth", "24", "-dpi", "96",
               "-auth", auth, "-nolisten", "tcp", "-rfbport", "-1", "-rfbunixpath", sock,
               "-rfbunixmode", "0600", "-SecurityTypes", "None", "-s", "0", "-noreset", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    char num[16] = {0};
    size_t n = 0;
    struct pollfd pf = {p[0], POLLIN, 0};
    while (pid > 0 && n < sizeof(num) - 1 && !strchr(num, '\n') && poll(&pf, 1, 8000) > 0) {
        ssize_t r = read(p[0], num + n, sizeof(num) - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(p[0]);
    if (pid > 0 && !isdigit((unsigned char)num[0])) {
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        return -1;
    }
    num[strcspn(num, "\n")] = '\0';
    snprintf(disp, cap, ":%s", num);
    return pid;
}

/* Copy layouts and the layout switch key from the main session. */
static void copy_keyboard(const char *disp) {
    Display *src = open_named(NULL, NULL);
    if (!src) return;
    Atom type; int fmt; unsigned long n = 0, left; unsigned char *d = NULL;
    char rules[5][128] = {{0}};
    if (XGetWindowProperty(src, DefaultRootWindow(src), XInternAtom(src, "_XKB_RULES_NAMES", False), 0, 256,
                           False, XA_STRING, &type, &fmt, &n, &left, &d) == Success && d && fmt == 8) {
        size_t off = 0;
        for (int i = 0; i < 5 && off < n; i++) {
            snprintf(rules[i], sizeof(rules[i]), "%s", (char *)d + off);
            off += strlen((char *)d + off) + 1;
        }
    }
    if (d) XFree(d);
    XCloseDisplay(src);
    if (!rules[2][0]) return;
    const char *argv[] = {"setxkbmap", "-display", disp, "-model", rules[1][0] ? rules[1] : "pc105",
                          "-layout", rules[2], "-variant", rules[3], "-option", "", "-option", rules[4], NULL};
    (void)run_quiet(argv, 5000);
}

/* Copy the i3 config without exec/exec_always, which would start the tray, panel,
 * compositor and daemons of the main session a second time. */
static bool write_i3_config(const char *home, const char *out_path) {
    char path[PATH_MAX];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) snprintf(path, sizeof(path), "%s/i3/config", xdg);
    else snprintf(path, sizeof(path), "%s/.config/i3/config", home);
    FILE *in = fopen(path, "re");
    if (!in) {
        snprintf(path, sizeof(path), "%s/.i3/config", home);
        in = fopen(path, "re");
    }
    if (!in) in = fopen("/etc/i3/config", "re");
    if (!in) return false;
    FILE *out = fopen(out_path, "we");
    if (!out) { fclose(in); return false; }
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    bool skipping = false, has_bar = false;
    while ((len = getline(&line, &cap, in)) > 0) {
        const char *p = line + strspn(line, " \t");
        bool cont = len >= 2 && line[len - 1] == '\n' && line[len - 2] == '\\';
        size_t word = strcspn(p, " \t\r\n");
        bool is_exec = (word == 4 && strncmp(p, "exec", 4) == 0) ||
                       (word == 11 && strncmp(p, "exec_always", 11) == 0);
        if (word == 3 && strncmp(p, "bar", 3) == 0) has_bar = true;
        bool skip = skipping || is_exec;
        if (!skip) fputs(line, out);
        skipping = skip && cont;
    }
    /* Panels such as polybar were autostarted: show at least the workspaces. */
    if (!has_bar) fputs("\nbar {\n    position bottom\n}\n", out);
    free(line);
    fclose(in);
    return fclose(out) == 0;
}

static pid_t start_session(const char *disp, const char *home, const char *i3cfg) {
    char custom[PATH_MAX];
    snprintf(custom, sizeof(custom), "%s/.config/tailremote/desktop-session", home);
    bool use_custom = access(custom, X_OK) == 0;
    if (!use_custom && (!tr_proc_find_in_path("i3") || !write_i3_config(home, i3cfg))) {
        fprintf(stderr, "[x11-desktop] no i3 and no executable %s\n", custom);
        return -1;
    }
    pid_t pid = fork();
    if (pid != 0) return pid;
    child_signals();
    setenv("DISPLAY", disp, 1);
    setenv("XDG_SESSION_TYPE", "x11", 1);
    if (!use_custom) setenv("XDG_CURRENT_DESKTOP", "i3", 1);
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("I3SOCK"); /* i3-msg must find this session's i3 through DISPLAY */
    unsetenv("SESSION_MANAGER");
    unsetenv("WINDOWID");
    if (chdir(home) != 0) _exit(126);
    /* A login shell gives programs the PATH and variables they have in a normal login. */
    const char *script = "[ -r ~/.profile ] && . ~/.profile; export DISPLAY=\"$0\"; exec \"$@\"";
    if (use_custom) execlp("bash", "bash", "-lc", script, disp, custom, (char *)NULL);
    else execlp("bash", "bash", "-lc", script, disp, "i3", "-c", i3cfg, (char *)NULL);
    _exit(127);
}

static int run_session(int w, int h, float scale) {
    char dir[PATH_MAX], auth[PATH_MAX], sock[PATH_MAX], cfg[PATH_MAX], state[PATH_MAX], tmp[PATH_MAX];
    if (!state_path(dir, sizeof(dir), NULL) || !state_path(auth, sizeof(auth), "xauth") ||
        !state_path(sock, sizeof(sock), "rfb") || !state_path(cfg, sizeof(cfg), "i3.conf") ||
        !state_path(state, sizeof(state), "display") || !state_path(tmp, sizeof(tmp), "display.tmp")) return 1;
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) { perror(dir); return 1; }
    struct stat st;
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || chmod(dir, 0700) != 0) return 1;
    unlink(state);
    unlink(sock);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_quit;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    const char *home = getenv("HOME");
    struct passwd *pw = getpwuid(getuid());
    if (!home || !home[0]) home = pw ? pw->pw_dir : NULL;
    unsigned char cookie[16];
    if (!home || !pw || !write_xauth(auth, cookie)) return 1;

    char disp[32];
    pid_t xvnc = start_xvnc(auth, sock, w, h, disp, sizeof(disp));
    if (xvnc < 0) { fprintf(stderr, "[x11-desktop] Xvnc did not start\n"); return 1; }

    int rc = 1;
    pid_t session = -1;
    static char proto[] = "MIT-MAGIC-COOKIE-1";
    XSetAuthorization(proto, sizeof(proto) - 1, (char *)cookie, 16);
    Display *dpy = open_named(disp, NULL);
    XSetAuthorization(NULL, 0, NULL, 0); /* the main session uses its own cookie */
    if (dpy) {
        /* Let this user's programs in without the cookie, and nobody else. */
        static char kind[] = "localuser";
        XServerInterpretedAddress si = {(int)strlen(kind), (int)strlen(pw->pw_name), kind, pw->pw_name};
        XHostAddress ha = {FamilyServerInterpreted, 0, (char *)&si};
        XAddHost(dpy, &ha);
        XSetWindowBackground(dpy, DefaultRootWindow(dpy), 0x2e3440);
        XClearWindow(dpy, DefaultRootWindow(dpy));
        set_scale(dpy, scale);
        XSync(dpy, False);
        copy_keyboard(disp);
        session = start_session(disp, home, cfg);
    }
    if (session > 0) {
        /* The host treats the state file as "ready". */
        FILE *fp = fopen(tmp, "we");
        if (fp) {
            fprintf(fp, "%s\n", disp);
            if (fclose(fp) == 0) (void)rename(tmp, state);
        }
        printf("Independent desktop on %s (%dx%d)\n", disp, w, h);
        fflush(stdout);
        while (!g_quit) {
            int status;
            if (waitpid(session, &status, WNOHANG) == session) { session = -1; break; }
            if (waitpid(xvnc, &status, WNOHANG) == xvnc) { xvnc = -1; break; }
            nap_ms(200);
        }
        rc = 0;
    }
    unlink(state);
    if (session > 0) kill(session, SIGTERM);
    if (xvnc > 0) {
        nap_ms(300); /* let programs save and close */
        kill(xvnc, SIGTERM);
        waitpid(xvnc, NULL, 0);
    }
    unlink(auth);
    unlink(sock);
    unlink(cfg);
    return rc; /* systemd ends whatever is left in the unit */
}

int tr_x11_desktop_cmd(int argc, char **argv) {
    const char *sub = argc > 0 ? argv[0] : "status";
    char name[32];
    if (strcmp(sub, "session") == 0 && argc == 4) {
        int w = atoi(argv[1]), h = atoi(argv[2]), s = atoi(argv[3]);
        if (w < 320 || h < 200 || w > 7680 || h > 4320 || s < 100 || s > 400) return 2;
        return run_session(w, h, (float)s / 100.0f);
    }
    if (strcmp(sub, "stop") == 0) {
        int rc = tr_x11_desktop_stop();
        puts(rc == 0 ? "Independent desktop closed." : "Independent desktop is not running.");
        return 0;
    }
    if (strcmp(sub, "status") == 0) {
        if (tr_x11_desktop_display(name, sizeof(name))) printf("Independent desktop: running on %s\n", name);
        else puts("Independent desktop: not running");
        return 0;
    }
    fprintf(stderr, "Usage: tailremote desktop [status|stop]\n");
    return 2;
}
