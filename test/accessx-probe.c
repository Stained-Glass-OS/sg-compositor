/* What an X program is sent of the keyboard (test/accessx-gate.sh): a window
 * that, once focused, appends "press CODE STATE" / "release CODE STATE" (the
 * X keycode and modifier mask, hex) to FILE for every key event.
 *
 *   accessx-probe FILE UPFILE
 *
 * Copyright (C) 2026 Stained Glass OS contributors
 * SPDX-License-Identifier: MIT
 */
#include <X11/Xlib.h>
#include <stdio.h>

int
main(int argc, char **argv)
{
	Display *d = XOpenDisplay(NULL);
	if (!d || argc < 3) {
		fprintf(stderr, "usage: accessx-probe FILE UPFILE (and a display)\n");
		return 2;
	}
	Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 400, 300, 0, 0, 0xffffff);
	XStoreName(d, w, "accessx-probe");
	XSelectInput(d, w, KeyPressMask | KeyReleaseMask | FocusChangeMask);
	XMapWindow(d, w);
	XSync(d, False);
	FILE *up = fopen(argv[2], "w");
	if (up) {
		fputs("up\n", up);
		fclose(up);
	}
	for (;;) {
		XEvent ev;
		XNextEvent(d, &ev);
		if (ev.type == KeyPress || ev.type == KeyRelease) {
			FILE *f = fopen(argv[1], "a");
			if (f) {
				fprintf(f, "%s %u %x\n", ev.type == KeyPress ? "press" : "release", ev.xkey.keycode, ev.xkey.state);
				fclose(f);
			}
		}
	}
}
