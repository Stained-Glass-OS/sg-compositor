/* What an X program is sent of the keyboard (test/accessx-gate.sh): a window
 * that, once focused, appends "press CODE STATE" / "release CODE STATE" (the
 * X keycode and modifier mask, hex) to FILE for every key event.
 *
 * Buttons: "button N press|release"; the pointer's last place (motion) in
 * MOTIONFILE.
 *
 *   accessx-probe FILE UPFILE [MOTIONFILE]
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
	Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1000, 700, 0, 0, 0xffffff);
	XStoreName(d, w, "accessx-probe");
	XSelectInput(d, w, KeyPressMask | KeyReleaseMask | FocusChangeMask | PointerMotionMask | ButtonPressMask | ButtonReleaseMask);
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
		if (ev.type == ButtonPress || ev.type == ButtonRelease) {
			FILE *f = fopen(argv[1], "a");
			if (f) {
				fprintf(f, "button %u %s\n", ev.xbutton.button, ev.type == ButtonPress ? "press" : "release");
				fclose(f);
			}
		}
		if (ev.type == MotionNotify && argc > 3) {
			FILE *f = fopen(argv[3], "w"); /* the last place only */
			if (f) {
				fprintf(f, "%d %d\n", ev.xmotion.x, ev.xmotion.y);
				fclose(f);
			}
		}
		if (ev.type == KeyPress || ev.type == KeyRelease) {
			FILE *f = fopen(argv[1], "a");
			if (f) {
				fprintf(f, "%s %u %x\n", ev.type == KeyPress ? "press" : "release", ev.xkey.keycode, ev.xkey.state);
				fclose(f);
			}
		}
	}
}
