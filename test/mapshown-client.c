/*
 * mapshown-client KIND N -- N plain X windows, one after another, painted once
 * by their background, as a program that shows a still window does.
 *   KIND top    ordinary windows
 *        popup  override-redirect ones, as menus and tooltips are
 *        gone   both, withdrawn 0 to 216 ms later, without waiting for anything
 *        idle   none: only a connection, as every session has
 * Prints "MAP id" when the X server has mapped one and "END id" a while later,
 * before it is destroyed; "DONE" at the end (test/mapshown-gate.sh).
 *
 * SPDX-License-Identifier: MIT
 */
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int c, char **v)
{
	Display *d = XOpenDisplay(NULL);

	if (!d || c < 3) return 1;
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(v[1], "idle")) {
		sleep(3600);
		return 0;
	}
	for (int i = 0; i < atoi(v[2]); i++) {
		XSetWindowAttributes a = {.background_pixel = 0x00ff00, .event_mask = StructureNotifyMask,
					  .override_redirect = !strcmp(v[1], "popup") || (!strcmp(v[1], "gone") && i % 4 > 1)};
		XEvent e;
		Window w = XCreateWindow(d, DefaultRootWindow(d), 10, 10, 300, 200, 0, CopyFromParent, InputOutput,
					 CopyFromParent, CWBackPixel | CWEventMask | CWOverrideRedirect, &a);
		XStoreName(d, w, "mapshown");
		XMapWindow(d, w);
		if (!strcmp(v[1], "gone")) {
			XFlush(d);
			usleep(i % 13 * 18000);   /* before, while and after the compositor hears of it */
			if (i & 1) XUnmapWindow(d, w);
			XDestroyWindow(d, w);
			XSync(d, 0);
			usleep(5000);
			continue;
		}
		do XNextEvent(d, &e); while (e.type != MapNotify);
		printf("MAP %lu\n", w);
		usleep(!strcmp(v[1], "popup") ? 800000 : 250000);   /* a menu is looked for in a picture of the screen */
		printf("END %lu\n", w);
		XDestroyWindow(d, w);
		XSync(d, 0);
		usleep(20000 + i % 17 * 1000);
	}
	printf("DONE\n");
	return 0;
}
