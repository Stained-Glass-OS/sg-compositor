/*
 * sg-compositor: lock mode and privileged clients (ADR 0009, ADR 0011).
 *
 * Copyright (C) 2026 David Hamner and the Stained Glass OS contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef CG_LOCK_H
#define CG_LOCK_H

#include <stdbool.h>
#include <sys/types.h>
#include <wayland-server-core.h>

struct cg_server;
struct cg_view;

struct cg_lock {
	struct cg_server *server;
	bool locked;
	/* The isolation is engaged for a secure prompt (elevation consent,
	 * ADR 0012), not a lock: same visibility and focus rules, but watchers
	 * are told "secure", so the lock service does not put up a lock screen,
	 * and RELEASE -- not UNLOCK -- ends it. A LOCK while secure turns it
	 * into a real lock, which RELEASE will then not undo. */
	bool secure;
	bool restoring; /* the keyboard is given back: no window comes to the front for it */
	struct cg_view *before; /* had the keyboard when it was locked; NULL: none, or gone */
	/* sg-compositor: the security screen (Ctrl+Alt+Del): isolated as for a
	 * lock, watchers told "sas"; SAS <action> ends it (Lock turns it into a
	 * real lock). */
	bool sas;

	/* Who may unlock and who may connect on the privileged socket: the
	 * machine session's account (sgsystem) and root. Taken from the kernel
	 * via SO_PEERCRED, never from anything a client says. */
	bool have_lock_uid;
	uid_t lock_uid;

	int lock_fd;
	struct wl_event_source *lock_source;
	int control_fd;
	struct wl_event_source *control_source;

	struct wl_list privileged; /* struct cg_privileged_client::link */

	/* -R: remote support (ADR 0010 pattern A). The control groups -- full
	 * paths, such as /system.slice/sg-wineserver.service, where the Windows
	 * services and the helpers they start run -- whose machine-account
	 * processes may capture the screen and inject input on the privileged
	 * socket. Another machine-account client there (the lock screen, a
	 * consent prompt, an elevated program) is still privileged -- seen and
	 * focusable while locked -- but is not offered capture or injection.
	 * Root always is. NULL (no -R): every privileged client is, as before. */
	const char *support_cgroups;
	/* -E: where elevated programs run (sg-brokerd's elevated control group,
	 * /system.slice/sg-brokerd.service/elevated). They run as the machine
	 * account, as the lock screen and the consent prompt do, but are none of
	 * those: on Windows an elevated program lives on the user's desktop and
	 * never on the secure desktop. A machine-account process there is
	 * refused the privileged socket (so nothing of it shows while the
	 * session is locked, and it captures and injects nothing), and the
	 * control socket's lock commands (UNLOCK, SECURE, SAS, ...); it may
	 * still hand over its own display (ELEVATED) and use what anyone in the
	 * session may. Root always may. NULL (no -E): as before. */
	const char *elevated_cgroups;
	/* Remote support captured the screen in the last few seconds: the frame
	 * round the screen shows (as the console shadow's does), so the person
	 * at the machine knows -- however short-lived the capturing connection. */
	bool support_capturing;
	struct wl_event_source *support_notice_timer;

	/* Globals only privileged clients may bind: screen capture, input
	 * injection, output and gamma control. */
	const struct wl_global *restricted[16];
	int n_restricted;
	/* Of those, the input injection ones (virtual keyboard and pointer):
	 * a view-only console shadow does not even see them. */
	const struct wl_global *input_globals[2];
	/* Screen capture for everyone else (public_capture.c): hidden from the
	 * privileged clients, which have the real one. */
	const struct wl_global *public_capture;

	/* WATCH connections: told "locked" / "unlocked" as it happens, so the
	 * lock service can put up the lock screen when Win+L is pressed. */
	struct wl_list watchers; /* struct cg_watcher::link */

	/* SESSION connections: the session's own programs (Wine's
	 * WTSRegisterSessionNotification) told "lock" / "unlock" when the user
	 * locks or unlocks (not for a secure prompt or the security screen),
	 * "remote-connect" / "remote-disconnect" when Remote Desktop takes the
	 * session or gives it back, "shadow-start" / "shadow-end" when a remote
	 * viewer starts or stops. What they were last told: */
	struct wl_list session_watchers; /* struct cg_watcher::link */
	bool told_locked, told_remote, told_shadow;
};

/* Tells the SESSION watchers what changed since they were last told. */
void lock_session_update(struct cg_lock *lock);

bool lock_init(struct cg_lock *lock, struct cg_server *server, const char *lock_socket,
	       const char *control_socket, const char *lock_uid, const char *support_cgroups,
	       const char *elevated_cgroups);
void lock_fini(struct cg_lock *lock);

/* Clients that connected on the privileged socket. */
bool lock_client_is_privileged(struct cg_lock *lock, const struct wl_client *client);
/* ... and of those, the ones that may capture and inject (root, remote
 * support: -R). */
bool lock_client_may_capture(struct cg_lock *lock, const struct wl_client *client);
bool lock_view_is_privileged(struct cg_lock *lock, struct cg_view *view);

/* May this view be seen, focused or receive input right now? While unlocked,
 * yes for everything; while locked, only privileged views. */
bool lock_view_allowed(struct cg_lock *lock, struct cg_view *view);

/* A view was just mapped. */
void lock_view_mapped(struct cg_lock *lock, struct cg_view *view);

/* Offer this global only to privileged clients. */
void lock_restrict_global(struct cg_lock *lock, const struct wl_global *global);
/* ... and, being input injection, not to a view-only console shadow. */
void lock_restrict_input_global(struct cg_lock *lock, const struct wl_global *global);

/* Console shadow (E1 pattern A): ends it, if there is one. */
void shadow_end(struct cg_server *server, const char *why);

void lock_engage(struct cg_lock *lock);

/* Remote Desktop takes the session (REMOTE) or gives it back (LOCAL, or
 * Ctrl+Alt+Del at the console). remote_attach writes the reply line. */
bool remote_attach(struct cg_server *server, char *reply, size_t len);
void remote_detach(struct cg_server *server, const char *why);
void lock_release(struct cg_lock *lock);
bool lock_secure_engage(struct cg_lock *lock);
void lock_secure_release(struct cg_lock *lock);
bool lock_sas_engage(struct cg_lock *lock);
bool lock_sas_action(struct cg_lock *lock, const char *action);

#endif
