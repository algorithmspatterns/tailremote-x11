#pragma once
/* Host -> viewer: copied text, copied files and files chosen in a dialog on the host. */
#include "tr_host_internal.h"

int tr_host_share_start(tr_host_t *host);
/* Stops the clipboard watcher and closes an open file dialog. Call after the HTTP servers stop. */
void tr_host_share_stop(tr_host_t *host);

/* GET /api/files/download?token= */
void tr_host_handle_download(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req);
/* POST /api/files/pick: opens the dialog. The files come later as a "file-offer" message. */
void tr_host_handle_pick(tr_host_t *host, tailhttp_conn_t *conn, const tailhttp_req_t *req,
                         bool is_direct_req);
bool tr_host_share_can_pick(void);
