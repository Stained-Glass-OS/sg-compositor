/*
 * Cage: A Wayland kiosk.
 *
 * Copyright (C) 2018-2020 Jente Hidskes
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200112L
#define _DEFAULT_SOURCE /* syscall(): pidfd_open, sg-compositor */

#include "config.h"

#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_gamma_control_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#if CAGE_HAS_XWAYLAND
#include <wlr/types/wlr_xcursor_manager.h>
#endif
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#if CAGE_HAS_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "elevated.h"
#include "idle_inhibit_v1.h"
#include "backdrop.h"
#include "basicdisplay.h"
#include "osd.h"
#include "output.h"
#include "public_capture.h"
#include "seat.h"
#include "server.h"
#include "stack.h"
#include "syncobj.h"
#include "view.h"
#include "xdg_shell.h"
#if CAGE_HAS_XWAYLAND
#include "xwayland.h"
#endif

void
server_terminate(struct cg_server *server)
{
	// Workaround for https://gitlab.freedesktop.org/wayland/wayland/-/merge_requests/421
	if (server->terminated) {
		return;
	}

	wl_display_terminate(server->wl_display);
}

static void
handle_display_destroy(struct wl_listener *listener, void *data)
{
	struct cg_server *server = wl_container_of(listener, server, display_destroy);
	server->terminated = true;
}

static int
sigchld_handler(int fd, uint32_t mask, void *data)
{
	struct cg_server *server = data;

	/* Close Cage's read pipe. */
	close(fd);

	if (mask & WL_EVENT_READABLE) {
		wlr_log(WLR_DEBUG, "Child process exited");
	} else if (mask & WL_EVENT_HANGUP) {
		wlr_log(WLR_DEBUG, "Child process closed normally");
	} else if (mask & WL_EVENT_ERROR) {
		wlr_log(WLR_DEBUG, "Connection closed by server");
	}

	server->return_app_code = true;
	server_terminate(server);
	return 0;
}

static bool
set_cloexec(int fd)
{
	int flags = fcntl(fd, F_GETFD);

	if (flags == -1) {
		wlr_log(WLR_ERROR, "Unable to set the CLOEXEC flag: fnctl failed");
		return false;
	}

	flags = flags | FD_CLOEXEC;
	if (fcntl(fd, F_SETFD, flags) == -1) {
		wlr_log(WLR_ERROR, "Unable to set the CLOEXEC flag: fnctl failed");
		return false;
	}

	return true;
}

/* sg-compositor: the session ends when the primary client (sg-run-explorer)
 * exits -- watched through a pidfd, which is readable exactly when that
 * process exits. The upstream pipe ended the session only once every holder
 * of its write end had gone, and every program the session started inherited
 * it (wineserver, Wine services, helpers): a sign-out whose explorer exited
 * left the compositor up, the session never ended (2026-10-09). */
static int
pidfd_open_compat(pid_t pid)
{
#ifdef SYS_pidfd_open
	if (getenv("SG_MUTANT_SESSION_END_PIPE_ONLY"))
		return -1;
	return (int)syscall(SYS_pidfd_open, pid, 0);
#else
	(void)pid;
	return -1;
#endif
}

static bool
spawn_primary_client(struct cg_server *server, char *argv[], pid_t *pid_out, struct wl_event_source **sigchld_source)
{
	int probe = pidfd_open_compat(getpid());
	if (probe >= 0) {
		close(probe);
		pid_t pid = fork();
		if (pid == 0) {
			sigset_t set;
			sigemptyset(&set);
			sigprocmask(SIG_SETMASK, &set, NULL);
			execvp(argv[0], argv);
			wlr_log_errno(WLR_ERROR, "Failed to spawn client");
			_exit(1);
		} else if (pid == -1) {
			wlr_log_errno(WLR_ERROR, "Unable to fork");
			return false;
		}
		*pid_out = pid;
		int pidfd = pidfd_open_compat(pid);
		if (pidfd >= 0 && set_cloexec(pidfd)) {
			struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
			*sigchld_source = wl_event_loop_add_fd(event_loop, pidfd, WL_EVENT_READABLE, sigchld_handler, server);
			wlr_log(WLR_DEBUG, "Child process created with pid %d (pidfd)", pid);
			return true;
		}
		wlr_log(WLR_ERROR, "pidfd_open failed for the session's client");
		return false;
	}

	int fd[2];
	if (pipe(fd) != 0) {
		wlr_log(WLR_ERROR, "Unable to create pipe");
		return false;
	}

	pid_t pid = fork();
	if (pid == 0) {
		sigset_t set;
		sigemptyset(&set);
		sigprocmask(SIG_SETMASK, &set, NULL);
		/* Close read, we only need write in the primary client process. */
		close(fd[0]);
		execvp(argv[0], argv);
		/* execvp() returns only on failure */
		wlr_log_errno(WLR_ERROR, "Failed to spawn client");
		_exit(1);
	} else if (pid == -1) {
		wlr_log_errno(WLR_ERROR, "Unable to fork");
		return false;
	}

	/* Set this early so that if we fail, the client process will be cleaned up properly. */
	*pid_out = pid;

	if (!set_cloexec(fd[0]) || !set_cloexec(fd[1])) {
		return false;
	}

	/* Close write, we only need read in Cage. */
	close(fd[1]);

	struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
	uint32_t mask = WL_EVENT_HANGUP | WL_EVENT_ERROR;
	*sigchld_source = wl_event_loop_add_fd(event_loop, fd[0], mask, sigchld_handler, server);

	wlr_log(WLR_DEBUG, "Child process created with pid %d", pid);
	return true;
}

static int
cleanup_primary_client(pid_t pid)
{
	int status;

	waitpid(pid, &status, 0);

	if (WIFEXITED(status)) {
		wlr_log(WLR_DEBUG, "Child exited normally with exit status %d", WEXITSTATUS(status));
		return WEXITSTATUS(status);
	} else if (WIFSIGNALED(status)) {
		/* Mimic Bash and other shells for the exit status */
		wlr_log(WLR_DEBUG, "Child was terminated by a signal (%d)", WTERMSIG(status));
		return 128 + WTERMSIG(status);
	}

	return 0;
}

static bool
drop_permissions(void)
{
	if (getuid() == 0 || getgid() == 0) {
		wlr_log(WLR_INFO, "Running as root user, this is dangerous");
		return true;
	}
	if (getuid() != geteuid() || getgid() != getegid()) {
		wlr_log(WLR_INFO, "setuid/setgid bit detected, dropping permissions");
		// Set the gid and uid in the correct order.
		if (setgid(getgid()) != 0 || setuid(getuid()) != 0) {
			wlr_log(WLR_ERROR, "Unable to drop root, refusing to start");
			return false;
		}
	}

	if (setgid(0) != -1 || setuid(0) != -1) {
		wlr_log(WLR_ERROR,
			"Unable to drop root (we shouldn't be able to restore it after setuid), refusing to start");
		return false;
	}

	return true;
}

static int
handle_signal(int signal, void *data)
{
	struct cg_server *server = data;

	switch (signal) {
	case SIGINT:
		/* Fallthrough */
	case SIGTERM:
		server_terminate(server);
		return 0;
	default:
		return 0;
	}
}

static void
usage(FILE *file, const char *cage)
{
	fprintf(file,
		"Usage: %s [OPTIONS] [--] APPLICATION\n"
		"\n"
		" -d\t Don't draw client side decorations, when possible\n"
		" -h\t Display this help message\n"
		" -m extend Extend the display across all connected outputs (default)\n"
		" -m last Use only the last connected output\n"
		" -s\t Allow VT switching\n"
		" -v\t Show the version number and exit\n"
		" -L path Privileged Wayland socket, for the lock screen and remote access\n"
		" -C path Control socket accepting LOCK, UNLOCK and STATUS\n"
		" -U uid  Account that may unlock and connect privileged (plus root)\n"
		" -R cgroups Comma-separated control groups whose -U processes may capture\n"
		"\t and inject on the privileged socket (remote support); others may not\n"
		" -E cgroups Comma-separated control groups of elevated programs: their -U\n"
		"\t processes are refused the privileged socket and the lock's commands\n"
		"\n"
		" Use -- when you want to pass arguments to APPLICATION\n",
		cage);
}

static bool
parse_args(struct cg_server *server, int argc, char *argv[])
{
	int c;
	while ((c = getopt(argc, argv, "dhm:svL:C:U:R:E:")) != -1) {
		switch (c) {
		case 'd':
			server->xdg_decoration = true;
			break;
		case 'h':
			usage(stdout, argv[0]);
			return false;
		case 'm':
			if (strcmp(optarg, "last") == 0) {
				server->output_mode = CAGE_MULTI_OUTPUT_MODE_LAST;
			} else if (strcmp(optarg, "extend") == 0) {
				server->output_mode = CAGE_MULTI_OUTPUT_MODE_EXTEND;
			}
			break;
		case 's':
			server->allow_vt_switch = true;
			break;
		case 'L':
			server->lock_socket = optarg;
			break;
		case 'C':
			server->control_socket = optarg;
			break;
		case 'U':
			server->lock_uid = optarg;
			break;
		case 'R':
			server->support_cgroups = optarg;
			break;
		case 'E':
			server->elevated_cgroups = optarg;
			break;
		case 'v':
			fprintf(stdout, "Cage version " CAGE_VERSION "\n");
			exit(0);
		default:
			usage(stderr, argv[0]);
			return false;
		}
	}

	if (optind >= argc) {
		usage(stderr, argv[0]);
		return false;
	}

	return true;
}

/* How much the compositor logs: errors only, unless an administrator asks
 * for more in /etc/stained-glass/compositor-log ("info" or "debug") --
 * root's file, so a display problem that comes and goes (David's monitor,
 * 2026-11-18) leaves a record without a rebuild. SG_COMPOSITOR_LOG in the
 * environment does the same for a gate. */
static enum wlr_log_importance
sg_log_level(void)
{
	char buf[16] = "";
	const char *v = getenv("SG_COMPOSITOR_LOG");
	if (!v) {
		FILE *f = fopen("/etc/stained-glass/compositor-log", "r");
		if (f) {
			if (!fgets(buf, sizeof(buf), f)) {
				buf[0] = 0;
			}
			fclose(f);
		}
		v = buf;
	}
	if (!strncmp(v, "debug", 5)) {
		return WLR_DEBUG;
	}
	if (!strncmp(v, "info", 4)) {
		return WLR_INFO;
	}
	return WLR_ERROR;
}

#if CAGE_HAS_XWAYLAND
/* sg-compositor: the session's X server is up (again): its windows' order is
 * followed (stack.c) */
static struct cg_server *xwayland_server;

static void
handle_xwayland_ready(struct wl_listener *listener, void *data)
{
	stack_connect(xwayland_server);
}
#endif

int
main(int argc, char *argv[])
{
	struct cg_server server = {0};
	struct wl_event_source *sigchld_source = NULL;
	pid_t pid = 0;
	int ret = 0, app_ret = 0;

	if (!parse_args(&server, argc, argv)) {
		return 1;
	}

#ifdef DEBUG
	wlr_log_init(WLR_DEBUG, NULL);
#else
	wlr_log_init(sg_log_level(), NULL);
#endif

	/* Wayland requires XDG_RUNTIME_DIR to be set. */
	if (!getenv("XDG_RUNTIME_DIR")) {
		wlr_log(WLR_ERROR, "XDG_RUNTIME_DIR is not set in the environment");
		return 1;
	}

	server.wl_display = wl_display_create();
	if (!server.wl_display) {
		wlr_log(WLR_ERROR, "Cannot allocate a Wayland display");
		return 1;
	}

	/* sg-compositor: before any global is created or any client can connect,
	 * so the global filter governs every bind. */
	if (!lock_init(&server.lock, &server, server.lock_socket, server.control_socket, server.lock_uid,
		       server.support_cgroups, server.elevated_cgroups)) {
		wlr_log(WLR_ERROR, "Cannot set up the lock and privileged sockets");
		return 1;
	}

	magnifier_init(&server);
	capture_border_init(&server);

	server.display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(server.wl_display, &server.display_destroy);

	struct wl_event_loop *event_loop = wl_display_get_event_loop(server.wl_display);
	struct wl_event_source *sigint_source = wl_event_loop_add_signal(event_loop, SIGINT, handle_signal, &server);
	struct wl_event_source *sigterm_source = wl_event_loop_add_signal(event_loop, SIGTERM, handle_signal, &server);

	/* sg-compositor: with no GPU driver (no DRM device), the Basic Display
	 * Adapter (basicdisplay.c): software rendering on the firmware's
	 * framebuffer, never a black screen. */
	const char *basic = getenv("SG_BASIC_DISPLAY");
	if (!basic || strcmp(basic, "1") != 0) {
		server.backend = wlr_backend_autocreate(event_loop, &server.session);
	}
	if (!server.backend && !(basic && strcmp(basic, "0") == 0)) {
		wlr_log(WLR_ERROR, "No GPU can be used: trying the Basic Display Adapter");
		basic_display_create(&server, event_loop);
	}
	if (!server.backend) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots backend");
		ret = 1;
		goto end;
	}

	/* sg-compositor: a headless backend on standby, for the output Remote
	 * Desktop takes the session to (remote_attach). Added before the backend
	 * starts, so it starts with it. */
	if (wlr_backend_is_multi(server.backend)) {
		server.remote_backend = wlr_headless_backend_create(event_loop);
		if (!server.remote_backend || !wlr_multi_backend_add(server.backend, server.remote_backend)) {
			wlr_log(WLR_ERROR, "No headless backend: Remote Desktop cannot take over this session");
			server.remote_backend = NULL;
		}
	}

	if (!drop_permissions()) {
		ret = 1;
		goto end;
	}

	server.renderer = wlr_renderer_autocreate(server.backend);
	if (!server.renderer && !getenv("WLR_RENDERER")) {
		/* sg-compositor: a GPU the kernel drives but nothing can render on
		 * (its GL driver missing or broken): render in software, scan out
		 * through the same GPU */
		wlr_log(WLR_ERROR, "The GPU cannot render: rendering in software (pixman)");
		setenv("WLR_RENDERER", "pixman", 1);
		server.renderer = wlr_renderer_autocreate(server.backend);
	}
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots renderer");
		ret = 1;
		goto end;
	}

	server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots allocator");
		ret = 1;
		goto end;
	}

	wlr_renderer_init_wl_display(server.renderer, server.wl_display);

	wl_list_init(&server.views);
	wl_list_init(&server.outputs);

	server.output_layout = wlr_output_layout_create(server.wl_display);
	if (!server.output_layout) {
		wlr_log(WLR_ERROR, "Unable to create output layout");
		ret = 1;
		goto end;
	}
	server.output_layout_change.notify = handle_output_layout_change;
	wl_signal_add(&server.output_layout->events.change, &server.output_layout_change);

	server.scene = wlr_scene_create();
	if (!server.scene) {
		wlr_log(WLR_ERROR, "Unable to create scene");
		ret = 1;
		goto end;
	}

	server.scene_output_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);

	/* sg-compositor: stacking layers, bottom to top (see server.h). */
	backdrop_init(&server);
	server.normal_tree = wlr_scene_tree_create(&server.scene->tree);
	/* capture borders: above every window, below the dimming and the secure layers */
	server.capture_border_tree = wlr_scene_tree_create(&server.scene->tree);
	/* the volume indicator (osd.c): over the windows too, below the dimming and the secure layers */
	osd_init(&server);
	server.dim_rect = wlr_scene_rect_create(&server.scene->tree, 1, 1, (float[4]) {0, 0, 0, 0.62f});
	if (server.dim_rect) {
		wlr_scene_node_set_enabled(&server.dim_rect->node, false);
	}
	server.privileged_tree = wlr_scene_tree_create(&server.scene->tree);
	/* the console shadow's frame (lock.c), over everything, even a lock
	 * screen: whoever is at the console sees that they are being viewed */
	server.shadow_frame_tree = wlr_scene_tree_create(&server.scene->tree);
	if (server.shadow_frame_tree) {
		for (int i = 0; i < 4; i++) {
			server.shadow_frame[i] = wlr_scene_rect_create(server.shadow_frame_tree, 1, 1,
								       (float[4]) {1.0f, 180.0f / 255.0f, 0.0f, 1.0f});
		}
		wlr_scene_node_set_enabled(&server.shadow_frame_tree->node, false);
	}
	if (!server.normal_tree || !server.privileged_tree) {
		wlr_log(WLR_ERROR, "Unable to create the scene layers");
		ret = 1;
		goto end;
	}
	elevated_init(&server);

	struct wlr_compositor *compositor = wlr_compositor_create(server.wl_display, 6, server.renderer);
	if (!compositor) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots compositor");
		ret = 1;
		goto end;
	}
	server.compositor = compositor;
	/* sg-compositor: explicit sync for NVIDIA's driver (syncobj.c) */
	cg_syncobj_init(server.wl_display, server.renderer, compositor);

	if (!wlr_subcompositor_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the wlroots subcompositor");
		ret = 1;
		goto end;
	}

	if (!wlr_data_device_manager_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the data device manager");
		ret = 1;
		goto end;
	}

	if (!wlr_primary_selection_v1_device_manager_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create primary selection device manager");
		ret = 1;
		goto end;
	}

	/* Configure a listener to be notified when new outputs are
	 * available on the backend. We use this only to detect the
	 * first output and ignore subsequent outputs. */
	server.new_output.notify = handle_new_output;
	wl_signal_add(&server.backend->events.new_output, &server.new_output);
	output_recover_init(&server);

	server.seat = seat_create(&server, server.backend);
	if (!server.seat) {
		wlr_log(WLR_ERROR, "Unable to create the seat");
		ret = 1;
		goto end;
	}

	server.idle = wlr_idle_notifier_v1_create(server.wl_display);
	if (!server.idle) {
		wlr_log(WLR_ERROR, "Unable to create the idle tracker");
		ret = 1;
		goto end;
	}

	server.idle_inhibit_v1 = wlr_idle_inhibit_v1_create(server.wl_display);
	if (!server.idle_inhibit_v1) {
		wlr_log(WLR_ERROR, "Cannot create the idle inhibitor");
		ret = 1;
		goto end;
	}
	server.new_idle_inhibitor_v1.notify = handle_idle_inhibitor_v1_new;
	wl_signal_add(&server.idle_inhibit_v1->events.new_inhibitor, &server.new_idle_inhibitor_v1);
	wl_list_init(&server.inhibitors);

	struct wlr_xdg_shell *xdg_shell = wlr_xdg_shell_create(server.wl_display, 4);
	if (!xdg_shell) {
		wlr_log(WLR_ERROR, "Unable to create the XDG shell interface");
		ret = 1;
		goto end;
	}
	server.new_xdg_toplevel.notify = handle_new_xdg_toplevel;
	wl_signal_add(&xdg_shell->events.new_toplevel, &server.new_xdg_toplevel);
	server.new_xdg_popup.notify = handle_new_xdg_popup;
	wl_signal_add(&xdg_shell->events.new_popup, &server.new_xdg_popup);

	struct wlr_xdg_decoration_manager_v1 *xdg_decoration_manager =
		wlr_xdg_decoration_manager_v1_create(server.wl_display);
	if (!xdg_decoration_manager) {
		wlr_log(WLR_ERROR, "Unable to create the XDG decoration manager");
		ret = 1;
		goto end;
	}
	wl_signal_add(&xdg_decoration_manager->events.new_toplevel_decoration, &server.xdg_toplevel_decoration);
	server.xdg_toplevel_decoration.notify = handle_xdg_toplevel_decoration;

	struct wlr_server_decoration_manager *server_decoration_manager =
		wlr_server_decoration_manager_create(server.wl_display);
	if (!server_decoration_manager) {
		wlr_log(WLR_ERROR, "Unable to create the server decoration manager");
		ret = 1;
		goto end;
	}
	wlr_server_decoration_manager_set_default_mode(
		server_decoration_manager, server.xdg_decoration ? WLR_SERVER_DECORATION_MANAGER_MODE_SERVER
								 : WLR_SERVER_DECORATION_MANAGER_MODE_CLIENT);

	if (!wlr_viewporter_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the viewporter interface");
		ret = 1;
		goto end;
	}

	struct wlr_presentation *presentation = wlr_presentation_create(server.wl_display, server.backend);
	if (!presentation) {
		wlr_log(WLR_ERROR, "Unable to create the presentation interface");
		ret = 1;
		goto end;
	}

	struct wlr_export_dmabuf_manager_v1 *export_dmabuf = wlr_export_dmabuf_manager_v1_create(server.wl_display);
	lock_restrict_global(&server.lock, export_dmabuf ? export_dmabuf->global : NULL);
	if (!export_dmabuf) {
		wlr_log(WLR_ERROR, "Unable to create the export DMABUF manager");
		ret = 1;
		goto end;
	}

	struct wlr_screencopy_manager_v1 *screencopy = wlr_screencopy_manager_v1_create(server.wl_display);
#ifndef SG_MUTANT_SCREENCOPY_UNRESTRICTED
	lock_restrict_global(&server.lock, screencopy ? screencopy->global : NULL);
#endif
	if (!screencopy) {
		wlr_log(WLR_ERROR, "Unable to create the screencopy manager");
		ret = 1;
		goto end;
	}
	/* everyone else may capture the screen, but not the secure screens (David) */
	if (!(server.lock.public_capture = public_capture_create(&server))) {
		wlr_log(WLR_ERROR, "Unable to create the public screen capture");
	}

	if (!wlr_single_pixel_buffer_manager_v1_create(server.wl_display)) {
		wlr_log(WLR_ERROR, "Unable to create the single pixel buffer manager");
		ret = 1;
		goto end;
	}

	if (!wlr_xdg_output_manager_v1_create(server.wl_display, server.output_layout)) {
		wlr_log(WLR_ERROR, "Unable to create the output manager");
		ret = 1;
		goto end;
	}

	server.output_manager_v1 = wlr_output_manager_v1_create(server.wl_display);
	if (!server.output_manager_v1) {
		wlr_log(WLR_ERROR, "Unable to create the output manager");
		ret = 1;
		goto end;
	}
	/* Not restricted: output_config_apply() refuses changes while locked. */
	server.output_manager_apply.notify = handle_output_manager_apply;
	wl_signal_add(&server.output_manager_v1->events.apply, &server.output_manager_apply);
	server.output_manager_test.notify = handle_output_manager_test;
	wl_signal_add(&server.output_manager_v1->events.test, &server.output_manager_test);

	/* sg-compositor: display power, for "turn off the screen after" (swayidle
	 * and wlopm). Offered to every client: turning a screen off is what any
	 * Windows program may do too (SC_MONITORPOWER), and input wakes it. */
	struct wlr_output_power_manager_v1 *output_power = wlr_output_power_manager_v1_create(server.wl_display);
	if (!output_power) {
		wlr_log(WLR_ERROR, "Unable to create the output power manager");
		ret = 1;
		goto end;
	}
	server.output_power_set_mode.notify = handle_output_power_set_mode;
	wl_signal_add(&output_power->events.set_mode, &server.output_power_set_mode);

	struct wlr_gamma_control_manager_v1 *gamma = wlr_gamma_control_manager_v1_create(server.wl_display);
	lock_restrict_global(&server.lock, gamma ? gamma->global : NULL);
	if (!gamma) {
		wlr_log(WLR_ERROR, "Unable to create the gamma control manager");
		ret = 1;
		goto end;
	}

	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard =
		wlr_virtual_keyboard_manager_v1_create(server.wl_display);
	if (!virtual_keyboard) {
		wlr_log(WLR_ERROR, "Unable to create the virtual keyboard manager");
		ret = 1;
		goto end;
	}
	lock_restrict_input_global(&server.lock, virtual_keyboard->global);
	wl_signal_add(&virtual_keyboard->events.new_virtual_keyboard, &server.new_virtual_keyboard);

	struct wlr_virtual_pointer_manager_v1 *virtual_pointer =
		wlr_virtual_pointer_manager_v1_create(server.wl_display);
	if (!virtual_pointer) {
		wlr_log(WLR_ERROR, "Unable to create the virtual pointer manager");
		ret = 1;
		goto end;
	}
	lock_restrict_input_global(&server.lock, virtual_pointer->global);
	wl_signal_add(&virtual_pointer->events.new_virtual_pointer, &server.new_virtual_pointer);

	server.relative_pointer_manager = wlr_relative_pointer_manager_v1_create(server.wl_display);
	if (!server.relative_pointer_manager) {
		wlr_log(WLR_ERROR, "Unable to create the relative pointer manager");
		ret = 1;
		goto end;
	}

#if CAGE_HAS_XWAYLAND
	struct wlr_xcursor_manager *xcursor_manager = NULL;
	struct wlr_xwayland *xwayland = wlr_xwayland_create(server.wl_display, compositor, true);
	server.xwayland = xwayland;
	xwayland_server = &server;
	struct wl_listener xwayland_ready = {.notify = handle_xwayland_ready};
	if (!xwayland) {
		wlr_log(WLR_ERROR, "Cannot create XWayland server");
	} else {
		wl_signal_add(&xwayland->events.ready, &xwayland_ready);
		server.new_xwayland_surface.notify = handle_xwayland_surface_new;
		wl_signal_add(&xwayland->events.new_surface, &server.new_xwayland_surface);

		xcursor_manager = wlr_xcursor_manager_create(DEFAULT_XCURSOR, XCURSOR_SIZE);
		if (!xcursor_manager) {
			wlr_log(WLR_ERROR, "Cannot create XWayland XCursor manager");
			ret = 1;
			goto end;
		}

		if (setenv("DISPLAY", xwayland->display_name, true) < 0) {
			wlr_log_errno(WLR_ERROR,
				      "Unable to set DISPLAY for XWayland. Clients may not be able to connect");
		} else {
			wlr_log(WLR_DEBUG, "XWayland is running on display %s", xwayland->display_name);
		}

		if (!wlr_xcursor_manager_load(xcursor_manager, 1)) {
			wlr_log(WLR_ERROR, "Cannot load XWayland XCursor theme");
		}
		struct wlr_xcursor *xcursor = wlr_xcursor_manager_get_xcursor(xcursor_manager, DEFAULT_XCURSOR, 1);
		if (xcursor) {
			struct wlr_xcursor_image *image = xcursor->images[0];
			wlr_xwayland_set_cursor(xwayland, image->buffer, image->width * 4, image->width, image->height,
						image->hotspot_x, image->hotspot_y);
		}
	}
#endif

	const char *socket = wl_display_add_socket_auto(server.wl_display);
	if (!socket) {
		wlr_log_errno(WLR_ERROR, "Unable to open Wayland socket");
		ret = 1;
		goto end;
	}

	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "Unable to start the wlroots backend");
		ret = 1;
		goto end;
	}
	basic_display_start(&server);

	if (setenv("WAYLAND_DISPLAY", socket, true) < 0) {
		wlr_log_errno(WLR_ERROR, "Unable to set WAYLAND_DISPLAY. Clients may not be able to connect");
	} else {
		wlr_log(WLR_DEBUG, "Cage " CAGE_VERSION " is running on Wayland display %s", socket);
	}

#if CAGE_HAS_XWAYLAND
	if (xwayland) {
		wlr_xwayland_set_seat(xwayland, server.seat->seat);
	}
#endif

	if (!spawn_primary_client(&server, argv + optind, &pid, &sigchld_source)) {
		ret = 1;
		goto end;
	}

	seat_center_cursor(server.seat);
	wl_display_run(server.wl_display);

#if CAGE_HAS_XWAYLAND
	stack_disconnect();
	wlr_xwayland_destroy(xwayland);
	server.xwayland = NULL;
	wlr_xcursor_manager_destroy(xcursor_manager);
#endif
	capture_border_fini(&server);
	magnifier_fini(&server);
	wl_display_destroy_clients(server.wl_display);

end:
	app_ret = cleanup_primary_client(pid);
	if (!ret && server.return_app_code)
		ret = app_ret;

	wl_event_source_remove(sigint_source);
	wl_event_source_remove(sigterm_source);
	if (sigchld_source) {
		wl_event_source_remove(sigchld_source);
	}
	seat_destroy(server.seat);
	/* This function is not null-safe, but we only ever get here
	   with a proper wl_display. */
	wl_display_destroy(server.wl_display);
	return ret;
}
