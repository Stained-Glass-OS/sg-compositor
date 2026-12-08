/* sg-compositor: the volume indicator (Windows 10's, at the top left of every
 * monitor when the volume keys change the volume). See osd.c. */
#ifndef CG_OSD_H
#define CG_OSD_H

#include <stdbool.h>

struct cg_server;

/* its layer: above every window, below the dimming and the secure layers */
void osd_init(struct cg_server *server);

/* show the volume (0..100) for a moment, on every monitor */
void osd_volume(int percent, bool muted);

#endif
