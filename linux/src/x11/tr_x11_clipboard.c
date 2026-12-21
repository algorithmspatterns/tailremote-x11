/*
 * X11 clipboard backend for TailRemote via xclip (owns the CLIPBOARD selection
 * in its own background process, so data survives without an X event loop here).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_input.h"
#include "tr_proc.h"
#include "tr_x11_clipboard.h"
#include "tr_x11_common.h"
#include "tr_x11_desktop.h"

#include <errno.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xfixes.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Each X server has its own clipboard: use the one the remote user works in. */
bool tr_x11_clipboard_display(char *out, size_t cap) {
    if (tr_x11_last_target_is_desktop() && tr_x11_desktop_enabled()) return tr_x11_desktop_display(out, cap);
    const char *d = getenv("DISPLAY");
    if (!d || !d[0]) return false;
    snprintf(out, cap, "%s", d);
    return true;
}

/* Map MIME names used by the host to X selection targets. */
static const char *mime_to_target(const char *mime) {
    if (!mime || !mime[0]) return "UTF8_STRING";
    if (strncmp(mime, "text/plain", 10) == 0) return "UTF8_STRING";
    return mime; /* text/html, text/uri-list, image/png are valid X targets as-is */
}

/* What the viewer wrote last. Its own text must not go back to it. */
static pthread_mutex_t g_own_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_own_hash;
static bool g_own_set;

static uint64_t hash_bytes(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint64_t h = 1469598103934665603ULL; /* FNV-1a */
    for (size_t i = 0; i < len; i++) h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

static void note_own(const void *data, size_t len) {
    pthread_mutex_lock(&g_own_mu);
    g_own_hash = hash_bytes(data, len);
    g_own_set = true;
    pthread_mutex_unlock(&g_own_mu);
}

static bool take_own(const void *data, size_t len) {
    pthread_mutex_lock(&g_own_mu);
    bool own = g_own_set && g_own_hash == hash_bytes(data, len);
    if (own) g_own_set = false;
    pthread_mutex_unlock(&g_own_mu);
    return own;
}

static char *read_target(const char *target, size_t *len_out) {
    char disp[128];
    if (!tr_proc_find_in_path("xclip") || !tr_x11_clipboard_display(disp, sizeof(disp))) return NULL;
    const char *argv[] = {"xclip", "-display", disp, "-o", "-selection", "clipboard", "-t", target, NULL};
    char *buf = NULL;
    int code = -1;
    if (tr_proc_capture(argv, 2000, 32u * 1024u * 1024u, false, &buf, len_out, &code) != 0 || code != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

static bool has_line(const char *lines, const char *want) {
    size_t n = strlen(want);
    for (const char *p = lines; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (strncmp(p, want, n) == 0 && (p[n] == '\n' || p[n] == '\0')) return true;
    }
    return false;
}

tr_x11_clip_kind_t tr_x11_clipboard_read_change(char **data_out, size_t *len_out) {
    *data_out = NULL;
    *len_out = 0;
    size_t len = 0;
    char *targets = read_target("TARGETS", &len);
    if (!targets) return TR_X11_CLIP_NONE;
    bool secret = has_line(targets, "x-kde-passwordManagerHint");
    bool files = has_line(targets, "text/uri-list");
    bool text = has_line(targets, "UTF8_STRING");
    /* Office programs add an image to copied text; then the text is what the user wants. */
    bool html = has_line(targets, "text/html");
    free(targets);
    if (secret) return TR_X11_CLIP_NONE;
    if (!files && !text) {
        char *own = html ? read_target("text/html", &len) : NULL;
        bool mine = own && take_own(own, len);
        free(own);
        return mine ? TR_X11_CLIP_NONE : TR_X11_CLIP_OTHER;
    }

    char *data = read_target(files ? "text/uri-list" : "UTF8_STRING", &len);
    if (!data) return TR_X11_CLIP_NONE;
    if (len == 0 || take_own(data, len)) {
        free(data);
        return TR_X11_CLIP_NONE;
    }
    *data_out = data;
    *len_out = len;
    return files ? TR_X11_CLIP_FILES : TR_X11_CLIP_TEXT;
}

static void nap_ms(int ms) { poll(NULL, 0, ms); }

void tr_x11_clipboard_watch(const atomic_bool *stop, void (*on_change)(void *), void *userdata) {
    if (!tr_proc_find_in_path("xclip")) return;
    while (!atomic_load(stop)) {
        bool desktop = tr_x11_last_target_is_desktop();
        atomic_bool dead;
        Display *dpy = tr_x11_open(desktop ? TR_X11_DESKTOP_ID : NULL, &dead);
        int event_base = 0, error_base = 0;
        if (!dpy || !XFixesQueryExtension(dpy, &event_base, &error_base)) {
            if (dpy) XCloseDisplay(dpy);
            for (int i = 0; i < 10 && !atomic_load(stop); i++) nap_ms(200);
            continue;
        }
        XFixesSelectSelectionInput(dpy, DefaultRootWindow(dpy), XInternAtom(dpy, "CLIPBOARD", False),
                                   XFixesSetSelectionOwnerNotifyMask);
        XFlush(dpy);
        while (!atomic_load(stop) && !atomic_load(&dead) && tr_x11_last_target_is_desktop() == desktop) {
            bool changed = false;
            while (!atomic_load(&dead) && XPending(dpy) > 0) {
                XEvent ev;
                XNextEvent(dpy, &ev);
                if (ev.type == event_base + XFixesSelectionNotify &&
                    ((XFixesSelectionNotifyEvent *)&ev)->owner != None) changed = true;
            }
            if (changed) {
                nap_ms(60); /* some programs take the selection several times in a row */
                if (XPending(dpy) > 0) continue; /* the next event reports the final contents */
                on_change(userdata);
                continue;
            }
            struct pollfd pfd = {.fd = ConnectionNumber(dpy), .events = POLLIN};
            poll(&pfd, 1, 250);
        }
        XCloseDisplay(dpy);
    }
}

int tr_clipboard_read(char *mime_out, size_t mime_cap, uint8_t **data_out, size_t *len_out) {
    if (!data_out || !len_out) return -1;
    *data_out = NULL;
    *len_out = 0;
    if (!tr_proc_find_in_path("xclip")) return -1;
    char disp[128];
    if (!tr_x11_clipboard_display(disp, sizeof(disp))) return -1;
    const char *argv[] = {"xclip", "-display", disp, "-o", "-selection", "clipboard", "-t", "UTF8_STRING", NULL};
    char *buf = NULL;
    size_t len = 0;
    int code = -1;
    if (tr_proc_capture(argv, 2000, 32u * 1024u * 1024u, false, &buf, &len, &code) != 0 || code != 0) {
        free(buf);
        return -1;
    }
    if (mime_out && mime_cap) snprintf(mime_out, mime_cap, "text/plain;charset=utf-8");
    *data_out = (uint8_t *)buf;
    *len_out = len;
    return 0;
}

int tr_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    if (!data && len) return -1;
    if (!tr_proc_find_in_path("xclip")) return -1;
    const char *target = mime_to_target(mime);
    char disp[128];
    if (!tr_x11_clipboard_display(disp, sizeof(disp))) return -1;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
    note_own(data, len);
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        dup2(pfd[0], STDIN_FILENO);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        tr_proc_close_fds_from(3);
        execlp("xclip", "xclip", "-display", disp, "-i", "-selection", "clipboard", "-t", target, (char *)NULL);
        _exit(127);
    }
    close(pfd[0]);
    /* Don't die on SIGPIPE if xclip exits early. */
    struct sigaction old_sa, ign_sa;
    memset(&ign_sa, 0, sizeof(ign_sa));
    ign_sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &ign_sa, &old_sa);
    size_t off = 0;
    int rc = 0;
    while (off < len) {
        ssize_t w = write(pfd[1], data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            rc = -1;
            break;
        }
        off += (size_t)w;
    }
    close(pfd[1]);
    sigaction(SIGPIPE, &old_sa, NULL);
    /* xclip forks a selection owner and the parent exits once stdin is consumed. */
    int status = 0;
    for (int i = 0; i < 300; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) rc = -1;
            return rc;
        }
        if (r < 0 && errno != EINTR) return -1;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return -1;
}
