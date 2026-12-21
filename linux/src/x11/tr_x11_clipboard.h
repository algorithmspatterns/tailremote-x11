#pragma once
/* Clipboard changes made by programs on the host. No Xlib types, so host code can include this. */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    TR_X11_CLIP_NONE,  /* empty, a password, or what this host itself wrote */
    TR_X11_CLIP_TEXT,  /* UTF-8 */
    TR_X11_CLIP_FILES, /* text/uri-list */
    TR_X11_CLIP_OTHER, /* an image or another format that is not sent */
} tr_x11_clip_kind_t;

/* X server whose clipboard is in use: the one where the remote user works. */
bool tr_x11_clipboard_display(char *out, size_t cap);

/* Blocks until *stop. Calls on_change after each change of the clipboard owner. */
void tr_x11_clipboard_watch(const atomic_bool *stop, void (*on_change)(void *), void *userdata);

/* Read the new contents. Free *data_out in all cases. */
tr_x11_clip_kind_t tr_x11_clipboard_read_change(char **data_out, size_t *len_out);
