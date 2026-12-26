/*
 * stack-fixture -- windows for the stacking gate (stack-gate.sh).
 *
 *   stack-fixture desktop LOG FIFO W H   a stand-in for Wine's desktop: the
 *                                        session's shell window, with the
 *                                        programs' windows as its children
 *   stack-fixture top LOG FIFO           a program with top-level windows
 *
 * Both take commands, one a line, on FIFO:
 *   new NAME X Y W H COLOUR [owner=NAME] [topmost] [explorer] [nopress] [clicks-through] [held]
 *   raise NAME | under NAME OTHER | move NAME X Y W H | shape NAME LEFT
 *   mark | ask NAME | yield (as Wine 12 on an elevated program's display)
 *   unmap NAME | map NAME | destroy NAME | fg NAME | grab | ungrab
 * and log what they get: PRESS/RELEASE/MOTION NAME x y, KEY NAME keysym.
 * A child pressed comes to the front as Wine brings it: right below the
 * topmost ones, its owner under it (not with "nopress").
 *
 * SPDX-License-Identifier: MIT
 */
#define _DEFAULT_SOURCE
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct win { char name[32], owner[32]; Window id; int topmost, nopress; };
static struct win wins[512];
static int n;
static Display *d;
static Window parent;
static int desktop;
static FILE *lg;

static struct win *named(const char *s) { for (int i = 0; i < n; i++) if (wins[i].id && !strcmp(wins[i].name, s)) return &wins[i]; return NULL; }
static struct win *of(Window w) { for (int i = 0; i < n; i++) if (wins[i].id == w) return &wins[i]; return NULL; }
static unsigned long colour(const char *s) { XColor c = {0}; XParseColor(d, DefaultColormap(d, 0), s, &c); XAllocColor(d, DefaultColormap(d, 0), &c); return c.pixel; }

/* right below the lowest of the topmost windows on top */
static void front(struct win *w)
{
	Window r, p, *c, below = None;
	unsigned k;
	XQueryTree(d, parent, &r, &p, &c, &k);
	for (unsigned i = k; i-- > 0;) {
		struct win *o = of(c[i]);
		if (o == w) continue;
		if (!o || !o->topmost) break;
		below = c[i];
	}
	if (c) XFree(c);
	if (below && below != w->id) XConfigureWindow(d, w->id, CWSibling | CWStackMode, &(XWindowChanges){.sibling = below, .stack_mode = Below});
	else if (!below) XRaiseWindow(d, w->id);
	for (int i = 0; i < n; i++) if (wins[i].id && !strcmp(wins[i].owner, w->name))
		XConfigureWindow(d, wins[i].id, CWSibling | CWStackMode, &(XWindowChanges){.sibling = w->id, .stack_mode = Above});
	struct win *o = named(w->owner);
	if (o) XConfigureWindow(d, o->id, CWSibling | CWStackMode, &(XWindowChanges){.sibling = w->id, .stack_mode = Below});
}

static void command(char *s)
{
	char *a[16]; int k = 0; struct win *w;
	for (char *t = strtok(s, " \n"); t && k < 16; t = strtok(NULL, " \n")) a[k++] = t;
	if (!k) return;
	if (!strcmp(a[0], "grab")) { XGrabServer(d); XSync(d, 0); return; }
	if (!strcmp(a[0], "ungrab")) { XUngrabServer(d); XSync(d, 0); return; }
	if (!strcmp(a[0], "mark")) { /* as Wine 12 does on an elevated display */
		unsigned long one = 1;
		XChangeProperty(d, DefaultRootWindow(d), XInternAtom(d, "_SG_WINE_DECIDES", 0), XA_CARDINAL, 32, 0, (void *) &one, 1);
	}
	if (!strcmp(a[0], "yield") || (!strcmp(a[0], "ask") && k > 1 && named(a[1]))) {
		XEvent e = {.xclient = {.type = ClientMessage, .window = DefaultRootWindow(d), .format = 32}};
		e.xclient.message_type = XInternAtom(d, a[0][0] == 'y' ? "_SG_YIELD" : "_NET_ACTIVE_WINDOW", 0);
		if (a[0][0] == 'a') { e.xclient.window = named(a[1])->id; e.xclient.data.l[0] = 1; }
		XSendEvent(d, DefaultRootWindow(d), 0, SubstructureRedirectMask | SubstructureNotifyMask, &e);
	}
	if (!strcmp(a[0], "drag") && k > 5 && (w = named(a[1]))) { /* drag NAME X Y STEPS MS: to and fro */
		for (int i = 0; i < atoi(a[4]); i++) { XMoveWindow(d, w->id, atoi(a[2]) + i % 200, atoi(a[3]) + i % 100); XSync(d, 0); usleep(atoi(a[5]) * 1000); }
	}
	if (!strcmp(a[0], "new") && k >= 7 && n < 512) {
		unsigned long one = 1;
		int held = 0;
		w = &wins[n++]; snprintf(w->name, 32, "%s", a[1]);
		w->id = XCreateSimpleWindow(d, parent, atoi(a[2]), atoi(a[3]), atoi(a[4]), atoi(a[5]), 0, 0, colour(a[6]));
		XSelectInput(d, w->id, ButtonPressMask | ButtonReleaseMask | PointerMotionMask | KeyPressMask);
		XStoreName(d, w->id, a[1]);
		for (int i = 7; i < k; i++) {
			if (!strncmp(a[i], "owner=", 6)) { snprintf(w->owner, 32, "%s", a[i] + 6); if (named(w->owner)) XSetTransientForHint(d, w->id, named(w->owner)->id); }
			if (!strcmp(a[i], "topmost")) { w->topmost = 1; XChangeProperty(d, w->id, XInternAtom(d, "_SG_TOPMOST", 0), XA_CARDINAL, 32, 0, (void *) &one, 1); }
			if (!strcmp(a[i], "explorer")) { w->topmost = 1; XSetClassHint(d, w->id, &(XClassHint){"explorer.exe", "explorer.exe"}); }
			if (!strcmp(a[i], "nopress")) w->nopress = 1;
			if (!strcmp(a[i], "held")) held = 1;
			if (!strcmp(a[i], "clicks-through")) XShapeCombineRectangles(d, w->id, 2 /* ShapeInput */, 0, 0, NULL, 0, ShapeSet, 0);
		}
		if (!desktop && held) { /* Wine 12: the foreground rules keep this one back */
			unsigned long zero = 0;
			XChangeProperty(d, w->id, XInternAtom(d, "_NET_WM_USER_TIME", 0), XA_CARDINAL, 32, 0, (void *) &zero, 1);
		}
		if (!desktop) {
			XSizeHints h = {.flags = USPosition | PPosition, .x = atoi(a[2]), .y = atoi(a[3])};
			XSetWMNormalHints(d, w->id, &h);
			XSetWMHints(d, w->id, &(XWMHints){.flags = InputHint, .input = 1});
		}
		XMapWindow(d, w->id);
		if (desktop && !w->topmost) front(w);
		fprintf(lg, "WINDOW %s %lu\n", w->name, w->id);
	} else if (k > 1 && (w = named(a[1]))) {
		if (!strcmp(a[0], "raise")) front(w);
		else if (!strcmp(a[0], "under") && k > 2 && named(a[2])) XConfigureWindow(d, w->id, CWSibling | CWStackMode, &(XWindowChanges){.sibling = named(a[2])->id, .stack_mode = Below});
		else if (!strcmp(a[0], "move") && k > 5) XMoveResizeWindow(d, w->id, atoi(a[2]), atoi(a[3]), atoi(a[4]), atoi(a[5]));
		else if (!strcmp(a[0], "shape") && k > 2 && !strcmp(a[2], "none")) XShapeCombineMask(d, w->id, ShapeBounding, 0, 0, None, ShapeSet);
		else if (!strcmp(a[0], "shape") && k > 2) XShapeCombineRectangles(d, w->id, ShapeBounding, 0, 0, &(XRectangle){0, 0, atoi(a[2]), 4000}, 1, ShapeSet, 0);
		else if (!strcmp(a[0], "unmap")) XUnmapWindow(d, w->id);
		else if (!strcmp(a[0], "map")) XMapWindow(d, w->id);
		else if (!strcmp(a[0], "destroy")) { XDestroyWindow(d, w->id); w->id = 0; }
		else if (!strcmp(a[0], "fg")) { long v = w->id; XChangeProperty(d, parent, XInternAtom(d, "_SG_FOREGROUND", 0), XA_WINDOW, 32, 0, (void *) &v, 1); }
	}
	XSync(d, 0);
	fprintf(lg, "DONE\n"); fflush(lg);
}

static int ignore(Display *x, XErrorEvent *e) { (void) x; (void) e; return 0; }

int main(int c, char **v)
{
	if (c < 4 || !(d = XOpenDisplay(NULL))) return 1;
	XSetErrorHandler(ignore);
	desktop = !strcmp(v[1], "desktop");
	lg = fopen(v[2], "a"); setvbuf(lg, NULL, _IOLBF, 0);
	parent = DefaultRootWindow(d);
	if (desktop) {
		int w = atoi(v[4]), h = atoi(v[5]);
		parent = XCreateSimpleWindow(d, parent, 0, 0, w, h, 0, 0, colour("#808080"));
		XSetClassHint(d, parent, &(XClassHint){"explorer.exe", "explorer.exe"});
		XStoreName(d, parent, "gate - Wine Desktop");
		XSetWMHints(d, parent, &(XWMHints){.flags = InputHint, .input = 1});
		XSelectInput(d, parent, ButtonPressMask | KeyPressMask | FocusChangeMask);
		XMapWindow(d, parent);
	}
	int fd = open(v[3], O_RDWR);
	char buf[4096]; int len = 0;
	fprintf(lg, "READY\n"); XFlush(d);
	for (;;) {
		struct pollfd p[2] = {{ConnectionNumber(d), POLLIN, 0}, {fd, POLLIN, 0}};
		while (XPending(d)) {
			XEvent e; XNextEvent(d, &e);
			struct win *w = of(e.xany.window);
			const char *name = w ? w->name : e.xany.window == parent ? "desktop" : "?";
			if (e.type == ButtonPress || e.type == ButtonRelease) {
				fprintf(lg, "%s %s %d %d\n", e.type == ButtonPress ? "PRESS" : "RELEASE", name, e.xbutton.x, e.xbutton.y);
				if (e.type == ButtonPress && w && desktop && !w->nopress && !w->topmost) front(w);
			} else if (e.type == MotionNotify) fprintf(lg, "MOTION %s %d %d\n", name, e.xmotion.x, e.xmotion.y);
			else if (e.type == KeyPress) fprintf(lg, "KEY %s %s\n", desktop ? "session" : name, XKeysymToString(XLookupKeysym(&e.xkey, 0)));
		}
		XFlush(d);
		if (poll(p, 2, -1) < 0) return 1;
		if (p[0].revents & (POLLHUP | POLLERR)) return 0;
		if (p[1].revents & POLLIN) {
			int r = read(fd, buf + len, sizeof(buf) - 1 - len); char *nl;
			if (r <= 0) continue;
			len += r; buf[len] = 0;
			while ((nl = strchr(buf, '\n'))) { *nl = 0; command(buf); len -= nl + 1 - buf; memmove(buf, nl + 1, len + 1); }
		}
	}
}
