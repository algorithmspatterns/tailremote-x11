#include "tr_host_share.h"

#include "tr_proc.h"
#ifdef TAILREMOTE_X11
#include "x11/tr_x11_clipboard.h"
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define SHARE_MAX_TOKENS   64
#define SHARE_MAX_FILES    32
#define SHARE_TOKEN_TTL_MS (60ULL * 60ULL * 1000ULL)
#define SHARE_INLINE_TEXT  (48u * 1024u)       /* longer text: the viewer fetches it over HTTP */
#define SHARE_MAX_TEXT     (2u * 1024u * 1024u)
#define PICK_TIMEOUT_MS    (10 * 60 * 1000)

typedef struct {
    char token[65];
    char path[PATH_MAX];
    uint64_t expires_ms;
} share_file_t;

struct tr_host_share {
    pthread_mutex_t mu;
    share_file_t files[SHARE_MAX_TOKENS]; /* ring: the oldest entry is replaced */
    size_t next;

    atomic_bool stop;
    pthread_t watch_thread;
    bool watch_started;

    pthread_t pick_thread;
    bool pick_started; /* the thread must be joined */
    bool pick_busy;
    char pick_owner[64];
    char pick_display[128];
    tr_host_t *host;
};

static const char *leaf_of(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

/* Send to the viewers of one owner, or to all of them if owner is NULL. */
static void broadcast(tr_host_t *host, const char *owner, const char *json, size_t len) {
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        tr_session_t *s = host->sessions[i];
        if (s && s->rtc && (!owner || strcmp(s->owner, owner) == 0)) {
            tailrtc_send_datachannel(s->rtc, json, len);
        }
    }
    pthread_mutex_unlock(&host->mu);
}

/* Offer regular files. Returns how many were offered. */
static size_t offer_files(struct tr_host_share *sh, const char *type, const char *owner,
                          char *const *paths, size_t count) {
    tr_jb_t jb;
    tr_jb_init(&jb, 1024);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "type", type);
    tr_jb_kv_arr_begin(&jb, "files");
    char first_name[256] = {0}, first_token[65] = {0};
    uint64_t first_size = 0;
    size_t offered = 0;
    for (size_t i = 0; i < count && offered < SHARE_MAX_FILES; ++i) {
        struct stat st;
        if (paths[i][0] != '/' || strlen(paths[i]) >= PATH_MAX) continue;
        if (stat(paths[i], &st) != 0 || !S_ISREG(st.st_mode)) continue;

        char token[65] = {0};
        tr_host_generate_random_hex(token, 16);
        pthread_mutex_lock(&sh->mu);
        share_file_t *f = &sh->files[sh->next];
        sh->next = (sh->next + 1) % SHARE_MAX_TOKENS;
        snprintf(f->token, sizeof(f->token), "%s", token);
        snprintf(f->path, sizeof(f->path), "%s", paths[i]);
        f->expires_ms = tr_host_now_ms() + SHARE_TOKEN_TTL_MS;
        pthread_mutex_unlock(&sh->mu);

        const char *name = leaf_of(paths[i]);
        tr_jb_obj_begin(&jb);
        tr_jb_kv_str(&jb, "name", name);
        tr_jb_kv_uint(&jb, "size", (uint64_t)st.st_size);
        tr_jb_kv_str(&jb, "token", token);
        tr_jb_obj_end(&jb);
        if (offered++ == 0) {
            snprintf(first_name, sizeof(first_name), "%s", name);
            snprintf(first_token, sizeof(first_token), "%s", token);
            first_size = (uint64_t)st.st_size;
        }
    }
    tr_jb_arr_end(&jb);
    /* The macOS and Windows hosts offer one file, in these fields. */
    tr_jb_kv_str(&jb, "name", first_name);
    tr_jb_kv_uint(&jb, "size", first_size);
    tr_jb_kv_str(&jb, "token", first_token);
    tr_jb_obj_end(&jb);
    size_t len = 0;
    char *json = tr_jb_take(&jb, &len);
    if (json && offered) broadcast(sh->host, owner, json, len);
    free(json);
    return offered;
}

void tr_host_handle_download(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req) {
    char token[65] = {0}, path[PATH_MAX] = {0};
    struct tr_host_share *sh = host->share;
    if (sh && tailhttp_query_param(req, "token", token, sizeof(token)) && token[0]) {
        uint64_t now = tr_host_now_ms();
        pthread_mutex_lock(&sh->mu);
        for (size_t i = 0; i < SHARE_MAX_TOKENS; ++i) {
            const share_file_t *f = &sh->files[i];
            if (f->token[0] && f->expires_ms > now && tailhttp_const_time_eq(token, f->token)) {
                snprintf(path, sizeof(path), "%s", f->path);
                break;
            }
        }
        pthread_mutex_unlock(&sh->mu);
    }
    struct stat st;
    if (!path[0] || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false);
        return;
    }

    /* RFC 6266: percent-encode everything that is not plain, so the name cannot break the header. */
    char headers[1024];
    size_t n = (size_t)snprintf(headers, sizeof(headers),
                                "Cache-Control: no-store\r\nContent-Disposition: attachment; filename*=UTF-8''");
    for (const char *p = leaf_of(path); *p && n + 6 < sizeof(headers); ++p) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.') headers[n++] = (char)c;
        else n += (size_t)snprintf(headers + n, sizeof(headers) - n, "%%%02X", c);
    }
    snprintf(headers + n, sizeof(headers) - n, "\r\n");
    if (tailhttp_send_file(conn, path, "application/octet-stream", headers) != 0) {
        /* Ignored by tailhttp if the response has already started. */
        tailhttp_send_error(conn, 404, "File is no longer available.", NULL, false);
    }
}

/* Split buf at line ends, in place. */
static size_t split_lines(char *buf, char **out, size_t cap) {
    size_t n = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\r\n", &save); line && n < cap; line = strtok_r(NULL, "\r\n", &save)) {
        out[n++] = line;
    }
    return n;
}

#ifdef TAILREMOTE_X11

bool tr_host_share_can_pick(void) { return tr_proc_find_in_path("zenity"); }

static void send_type_only(tr_host_t *host, const char *type) {
    char json[64];
    int n = snprintf(json, sizeof(json), "{\"type\":\"%s\"}", type);
    broadcast(host, NULL, json, (size_t)n);
}

static void send_text(tr_host_t *host, const char *text, size_t len) {
    if (len > SHARE_MAX_TEXT) return;
    if (len > SHARE_INLINE_TEXT) {
        static const char fetch[] = "{\"type\":\"clipboard-text\",\"fetch\":true}";
        broadcast(host, NULL, fetch, sizeof(fetch) - 1);
        return;
    }
    tr_jb_t jb;
    tr_jb_init(&jb, len + 64);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "type", "clipboard-text");
    tr_jb_kv_str(&jb, "text", text);
    tr_jb_obj_end(&jb);
    size_t jlen = 0;
    char *json = tr_jb_take(&jb, &jlen);
    if (json) broadcast(host, NULL, json, jlen);
    free(json);
}

static bool have_viewer(tr_host_t *host) {
    bool found = false;
    pthread_mutex_lock(&host->mu);
    for (int i = 0; i < TR_MAX_SESSIONS; ++i) {
        if (host->sessions[i] && atomic_load(&host->sessions[i]->connected)) found = true;
    }
    pthread_mutex_unlock(&host->mu);
    return found;
}

static void on_clipboard_change(void *userdata) {
    struct tr_host_share *sh = (struct tr_host_share *)userdata;
    if (!have_viewer(sh->host)) return;
    char *data = NULL;
    size_t len = 0;
    switch (tr_x11_clipboard_read_change(&data, &len)) {
    case TR_X11_CLIP_NONE:
        break;
    case TR_X11_CLIP_TEXT:
        send_text(sh->host, data, len);
        break;
    case TR_X11_CLIP_FILES: {
        char *lines[SHARE_MAX_FILES * 2];
        size_t n = split_lines(data, lines, SHARE_MAX_FILES * 2);
        size_t valid = 0;
        for (size_t i = 0; i < n; ++i) {
            /* file:///path or file://host/path */
            if (strncmp(lines[i], "file://", 7) != 0) continue;
            char *p = strchr(lines[i] + 7, '/');
            if (p && tailhttp_percent_decode(p, p, strlen(p) + 1)) lines[valid++] = p;
        }
        if (offer_files(sh, "clipboard-file", NULL, lines, valid) == 0) {
            send_type_only(sh->host, "clipboard-rich");
        }
        break;
    }
    case TR_X11_CLIP_OTHER:
        /* The viewer must know that its own clipboard is now the older one. */
        send_type_only(sh->host, "clipboard-rich");
        break;
    }
    free(data);
}

static void *watch_main(void *arg) {
    struct tr_host_share *sh = (struct tr_host_share *)arg;
    tr_x11_clipboard_watch(&sh->stop, on_clipboard_change, sh);
    return NULL;
}

static void *pick_main(void *arg) {
    struct tr_host_share *sh = (struct tr_host_share *)arg;
    char display[160];
    snprintf(display, sizeof(display), "DISPLAY=%s", sh->pick_display);
    const char *argv[] = {"env", display, "GDK_BACKEND=x11", "zenity", "--file-selection", "--multiple",
                          "--separator=\n", "--title=TailRemote: send files to the viewer", NULL};
    char *out = NULL;
    size_t len = 0;
    int code = -1;
    if (tr_proc_capture_cancellable(argv, PICK_TIMEOUT_MS, 1024u * 1024u, false, &sh->stop,
                                    &out, &len, &code) == 0 && code == 0 && out) {
        char *lines[SHARE_MAX_FILES];
        offer_files(sh, "file-offer", sh->pick_owner, lines, split_lines(out, lines, SHARE_MAX_FILES));
    }
    free(out);
    pthread_mutex_lock(&sh->mu);
    sh->pick_busy = false;
    pthread_mutex_unlock(&sh->mu);
    return NULL;
}

void tr_host_handle_pick(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                         bool is_direct_req) {
    struct tr_host_share *sh = host->share;
    if (!sh || !tr_host_share_can_pick()) {
        tailhttp_send_error(conn, 501, "Install zenity on the remote computer to choose files.", NULL, false);
        return;
    }
    char owner[64];
    tr_host_get_caller_ip(host, req, is_direct_req, owner, sizeof(owner));

    pthread_mutex_lock(&sh->mu);
    if (sh->pick_busy) {
        pthread_mutex_unlock(&sh->mu);
        tailhttp_send_error(conn, 409, "The file dialog is already open on the remote screen.", NULL, false);
        return;
    }
    if (sh->pick_started) {
        pthread_join(sh->pick_thread, NULL); /* it has already released the lock for the last time */
        sh->pick_started = false;
    }
    snprintf(sh->pick_owner, sizeof(sh->pick_owner), "%s", owner);
    bool ok = !atomic_load(&sh->stop) &&
              tr_x11_clipboard_display(sh->pick_display, sizeof(sh->pick_display)) &&
              pthread_create(&sh->pick_thread, NULL, pick_main, sh) == 0;
    sh->pick_started = sh->pick_busy = ok;
    pthread_mutex_unlock(&sh->mu);
    if (!ok) tailhttp_send_error(conn, 500, "Could not open the file dialog.", NULL, false);
    else tailhttp_send_json(conn, 200, "{}", 2, NULL);
}

#else

bool tr_host_share_can_pick(void) { return false; }

void tr_host_handle_pick(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                         bool is_direct_req) {
    (void)host;
    (void)req;
    (void)is_direct_req;
    (void)split_lines;
    (void)offer_files;
    tailhttp_send_error(conn, 501, "This host cannot open a file dialog.", NULL, false);
}

#endif

int tr_host_share_start(tr_host_t *host) {
    struct tr_host_share *sh = (struct tr_host_share *)calloc(1, sizeof(*sh));
    if (!sh) return -1;
    pthread_mutex_init(&sh->mu, NULL);
    sh->host = host;
    host->share = sh;
#ifdef TAILREMOTE_X11
    sh->watch_started = pthread_create(&sh->watch_thread, NULL, watch_main, sh) == 0;
#endif
    return 0;
}

void tr_host_share_stop(tr_host_t *host) {
    struct tr_host_share *sh = host->share;
    if (!sh) return;
    atomic_store(&sh->stop, true);
    if (sh->watch_started) pthread_join(sh->watch_thread, NULL);
    if (sh->pick_started) pthread_join(sh->pick_thread, NULL);
    host->share = NULL;
    pthread_mutex_destroy(&sh->mu);
    free(sh);
}
