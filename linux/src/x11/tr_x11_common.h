#pragma once
/* Shared helpers between the X11 capture, input and desktop backends. */
#include <X11/Xlib.h>
#include <stdatomic.h>
#include <stdbool.h>

#include "tr_capture.h"

/*
 * Open the X server that owns display_id: the independent desktop for its id, the
 * user's own session ($DISPLAY) otherwise. X protocol errors never end the process.
 * If `dead` is given, it is set when the server goes away; it must outlive the connection.
 */
Display *tr_x11_open(const char *display_id, atomic_bool *dead);
/* X errors seen by the calling thread so far. Compare before and after an XSync. */
unsigned tr_x11_error_count(void);

/* Enumerate XRandR monitors on an already-open connection. */
int tr_x11_list_displays_dpy(Display *dpy, tr_display_t *out, int max_out);
/* Geometry of the independent desktop on its own connection. */
bool tr_x11_desktop_geometry(Display *dpy, tr_display_t *out);
/* Resolve display_id (NULL/"" = primary) to its geometry. */
bool tr_x11_resolve_display(Display *dpy, const char *display_id, tr_display_t *out);
/* True while some viewer session asked to keep the screen awake. */
bool tr_x11_idle_inhibit_active(void);
/* True if the last remote input or session went to the independent desktop. */
bool tr_x11_last_target_is_desktop(void);
