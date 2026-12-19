#pragma once
/*
 * Independent desktop: a separate Xvnc server with its own i3 session, so the
 * remote user and the local user each have their own pointer and keyboard focus.
 * No Xlib types here, so host code can include this header.
 */
#include <stdbool.h>
#include <stddef.h>

#define TR_X11_DESKTOP_ID "DESKTOP"
#define TR_X11_DESKTOP_UNIT "tailremote-desktop"

/* `tailremote up --desktop`: "Add virtual display" starts the independent desktop. */
void tr_x11_desktop_enable(bool on);
bool tr_x11_desktop_enabled(void);

/* True for the desktop's display id (only while the mode is enabled). */
bool tr_x11_is_desktop_id(const char *display_id);

/* X display name (":N") of the running desktop. False if it is not running. */
bool tr_x11_desktop_display(char *out, size_t cap);

/* Start the desktop if needed and resize it. Returns 0 on success. */
int tr_x11_desktop_ensure(int width, int height, float scale);

/* Close the desktop and every program in it. Returns 0 if it was running. */
int tr_x11_desktop_stop(void);

/* `tailremote desktop ...` */
int tr_x11_desktop_cmd(int argc, char **argv);
