/*
 * sg-compositor: the secure prompt's backdrop -- a dimmed picture of the desktop
 * behind the consent prompt, as Windows' secure desktop shows it (secure_backdrop.c).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef CG_SECURE_BACKDROP_H
#define CG_SECURE_BACKDROP_H

#include <stdbool.h>
#include <wlr/util/box.h>

struct cg_server;

/* the desktop as it is now, every output, taken by the compositor itself */
void secure_backdrop_snapshot(struct cg_server *server);
/* shown round HOLES (layout coordinates: the prompt's windows), over the prompt's own screen */
bool secure_backdrop_show(struct cg_server *server, const struct wlr_box *holes, int n_holes);
/* the secure prompt engages: the picture taken and shown whole until the prompt's windows are known */
void secure_backdrop_engage(struct cg_server *server);
/* gone, the picture with it */
void secure_backdrop_clear(struct cg_server *server);

#endif
