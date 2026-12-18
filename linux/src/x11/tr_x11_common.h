#pragma once
/* Shared helpers between the X11 capture and input backends. */
#include <X11/Xlib.h>
#include <stdbool.h>

#include "tr_capture.h"

/* Enumerate XRandR monitors on an already-open connection. */
int tr_x11_list_displays_dpy(Display *dpy, tr_display_t *out, int max_out);
/* Resolve display_id (NULL/"" = primary) to its geometry. */
bool tr_x11_resolve_display(Display *dpy, const char *display_id, tr_display_t *out);
/* True while some viewer session asked to keep the screen awake. */
bool tr_x11_idle_inhibit_active(void);
