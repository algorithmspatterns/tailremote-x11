/*
 * X11 clipboard backend for TailRemote via xclip (owns the CLIPBOARD selection
 * in its own background process, so data survives without an X event loop here).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "tr_input.h"
#include "tr_proc.h"
#include "tr_x11_common.h"
#include "tr_x11_desktop.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Each X server has its own clipboard: use the one the remote user works in. */
static bool clipboard_display(char *out, size_t cap) {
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

int tr_clipboard_read(char *mime_out, size_t mime_cap, uint8_t **data_out, size_t *len_out) {
    if (!data_out || !len_out) return -1;
    *data_out = NULL;
    *len_out = 0;
    if (!tr_proc_find_in_path("xclip")) return -1;
    char disp[128];
    if (!clipboard_display(disp, sizeof(disp))) return -1;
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
    if (!clipboard_display(disp, sizeof(disp))) return -1;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return -1;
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
