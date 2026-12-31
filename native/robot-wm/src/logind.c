#include "robot_wm.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#ifdef HAVE_LIBSYSTEMD
#include <systemd/sd-bus.h>
#endif

void robot_logind_init(struct robot_server *server) {
	server->logind_inhibit_fd = -1;
	if (server->headless_mode) {
		return;
	}

#ifdef HAVE_LIBSYSTEMD
	sd_bus *bus = NULL;
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;

	int r = sd_bus_open_system(&bus);
	if (r < 0) {
		wlr_log(WLR_ERROR, "Failed to open system D-Bus for logind inhibitor: %s",
			strerror(-r));
		return;
	}

	r = sd_bus_call_method(
		bus,
		"org.freedesktop.login1",
		"/org/freedesktop/login1",
		"org.freedesktop.login1.Manager",
		"Inhibit",
		&error,
		&reply,
		"ssss",
		"handle-power-key:handle-suspend-key:handle-lid-switch",
		"robot-wm",
		"Robot Shell handles hardware power and foldable lid keys",
		"block");
	if (r < 0) {
		wlr_log(WLR_ERROR, "Failed to acquire systemd-logind inhibitor: %s (%s)",
			error.message ? error.message : strerror(-r),
			error.name ? error.name : "unknown");
		goto out;
	}

	int fd = -1;
	r = sd_bus_message_read(reply, "h", &fd);
	if (r < 0 || fd < 0) {
		wlr_log(WLR_ERROR, "Failed to read logind inhibitor fd: %s",
			r < 0 ? strerror(-r) : "invalid fd");
		goto out;
	}

	/* Duplicate fd because sd_bus_message_unref() closes the message's own fd */
	int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (dup_fd < 0) {
		wlr_log(WLR_ERROR, "Failed to dup logind inhibitor fd: %s", strerror(errno));
		goto out;
	}

	server->logind_inhibit_fd = dup_fd;
	wlr_log(WLR_INFO,
		"Acquired systemd-logind inhibitor lock (handle-power-key:handle-suspend-key:handle-lid-switch, fd=%d)",
		dup_fd);

out:
	sd_bus_error_free(&error);
	sd_bus_message_unref(reply);
	sd_bus_unref(bus);
#else
	wlr_log(WLR_INFO, "Built without libsystemd; skipping logind inhibitor lock");
#endif
}

void robot_logind_finish(struct robot_server *server) {
	if (server->logind_inhibit_fd >= 0) {
		close(server->logind_inhibit_fd);
		server->logind_inhibit_fd = -1;
	}
}
