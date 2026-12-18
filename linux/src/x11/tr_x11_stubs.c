/*
 * Hyprland/Wayland-only features that have no X11 implementation (yet):
 * drop-target probing via hyprctl, native Wayland drag-and-drop, and the
 * layer-shell Hub UI. The host falls back to Downloads/clipboard for drops,
 * and `tailremote up` / `tailremote status` replace the Hub UI.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "panel/tr_panel.h"
#include "tr_input.h"
#include "tr_wayland_dnd.h"

#include <stdio.h>
#include <string.h>

int tr_drop_target_probe(double norm_x, double norm_y, const char *display_id,
                         tr_drop_target_t *out) {
    (void)norm_x; (void)norm_y; (void)display_id;
    if (out) memset(out, 0, sizeof(*out));
    return -1;
}

int tr_drop_target_resolve_tracked_window(const char *window_id,
                                          int rel_x, int rel_y,
                                          int orig_w, int orig_h,
                                          double *out_nx, double *out_ny,
                                          char *out_display, size_t out_display_cap) {
    (void)window_id; (void)rel_x; (void)rel_y; (void)orig_w; (void)orig_h;
    (void)out_nx; (void)out_ny;
    if (out_display && out_display_cap) out_display[0] = '\0';
    return -1;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y,
                                       const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    (void)norm_x; (void)norm_y; (void)display_id; (void)uri_list; (void)uri_len;
    return TR_WL_DND_UNAVAILABLE;
}

int tr_panel_run(const tr_panel_config_t *cfg) {
    (void)cfg;
    fprintf(stderr,
            "The Hub UI needs a Wayland compositor (layer-shell) and is not available in the X11 build.\n"
            "Use 'tailremote up' to run the host and 'tailremote status' to see the connect URL.\n");
    return 1;
}

int tr_panel_render_preview(const tr_panel_config_t *cfg) {
    return tr_panel_run(cfg);
}
