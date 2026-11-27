// SPDX-FileCopyrightText: © 2026 Red Hat, LLC
// SPDX-License-Identifier: Apache-2.0
/*
 * somd - SOM daemon for HiFive Premier P550
 *
 * Host-side responder for the BMC UART protocol. Listens on SoC UART2
 * (typically /dev/ttyS2), receives framed requests from the BMC, and
 * replies with board status, thermal data, etc.
 *
 * Usage: somd [-d /dev/ttyS2] [-f]
 *   -d  Serial device path (default: /dev/ttyS2)
 *   -f  Run in foreground (default: background via systemd)
 */

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <termios.h>
#include <unistd.h>

#include "hfp_protocol.h"

#ifndef SYSFS_ROOT
#define SYSFS_ROOT "/sys"
#endif

static int use_syslog = 1;
static int verbose;

static void log_msg(int priority, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	if (use_syslog) {
		vsyslog(priority, fmt, ap);
	} else {
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	}
	va_end(ap);
}

static int serial_open(const char *path)
{
	struct termios tty;
	int fd;

	fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) {
		log_msg(LOG_ERR, "open %s: %s", path, strerror(errno));
		return -1;
	}

	if (tcgetattr(fd, &tty) < 0) {
		log_msg(LOG_ERR, "tcgetattr: %s", strerror(errno));
		close(fd);
		return -1;
	}

	cfmakeraw(&tty);
	cfsetispeed(&tty, B115200);
	cfsetospeed(&tty, B115200);

	tty.c_cflag &= ~(CSIZE | PARENB | CSTOPB | CRTSCTS);
	tty.c_cflag |= CS8 | CLOCAL | CREAD;
	tty.c_cc[VMIN] = 1;
	tty.c_cc[VTIME] = 0;

	if (tcsetattr(fd, TCSANOW, &tty) < 0) {
		log_msg(LOG_ERR, "tcsetattr: %s", strerror(errno));
		close(fd);
		return -1;
	}

	tcflush(fd, TCIOFLUSH);
	return fd;
}

static int read_exact(int fd, void *buf, size_t len)
{
	size_t pos = 0;
	uint8_t *p = buf;

	while (pos < len) {
		ssize_t n = read(fd, p + pos, len - pos);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		pos += n;
	}
	return 0;
}

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int write_exact(int fd, const void *buf, size_t len)
{
	size_t pos = 0;
	const uint8_t *p = buf;
	int64_t deadline = monotonic_ms() + 1000;

	while (pos < len) {
		ssize_t n = write(fd, p + pos, len - pos);

		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			int remaining = (int)(deadline - monotonic_ms());

			if (remaining <= 0 || poll(&pfd, 1, remaining) == 0) {
				errno = ETIMEDOUT;
				return -1;
			}
			if (!(pfd.revents & POLLOUT))
				return -1;
			continue;
		}
		if (n <= 0)
			return -1;
		pos += n;
	}
	return 0;
}

/*
 * Scan the byte stream for the 4-byte magic header.
 * Returns 0 on success with the header already consumed, -1 on error.
 */
static int sync_to_header(int fd)
{
	const uint8_t hdr[] = {
		(HFP_MAGIC_HEADER >>  0) & 0xFF,
		(HFP_MAGIC_HEADER >>  8) & 0xFF,
		(HFP_MAGIC_HEADER >> 16) & 0xFF,
		(HFP_MAGIC_HEADER >> 24) & 0xFF,
	};
	int match = 0;
	uint8_t byte;

	for (;;) {
		ssize_t n = read(fd, &byte, 1);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;

		if (verbose > 1)
			log_msg(LOG_DEBUG, "rx byte: 0x%02x (match=%d)", byte, match);

		if (byte == hdr[match]) {
			match++;
			if (match == 4) {
				if (verbose)
					log_msg(LOG_INFO, "header sync");
				return 0;
			}
		} else {
			match = (byte == hdr[0]) ? 1 : 0;
		}
	}
	return -1;
}

/* Sysfs text attributes have one line. Reject a truncated or empty value. */
static int read_attr(const char *dir, const char *name, char *value, size_t size)
{
	char path[PATH_MAX];
	FILE *file;
	int ret = -1;

	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path))
		return -1;
	file = fopen(path, "r");
	if (!file)
		return -1;
	if (fgets(value, size, file)) {
		size_t n = strcspn(value, "\n");
		if (n && (value[n] == '\n' || feof(file))) {
			value[n] = '\0';
			ret = 0;
		}
	}
	fclose(file);
	return ret;
}

static int32_t read_sensor(const char *dir, const char *name)
{
	char buf[32], *end;
	long val;

	if (read_attr(dir, name, buf, sizeof(buf)) < 0)
		return -1;
	errno = 0;
	val = strtol(buf, &end, 10);
	if (errno || end == buf || *end || val < INT32_MIN || val > INT32_MAX)
		return -1;
	return (int32_t)val;
}

static struct hfp_pvt_info read_pvt(void)
{
	struct hfp_pvt_info pvt = { .cpu_temp = -1, .npu_temp = -1, .fan_speed = -1 };
	glob_t dirs = {0};

	if (glob(SYSFS_ROOT "/class/hwmon/hwmon[0-9]*", 0, NULL, &dirs) == 0) {
		for (size_t i = 0; i < dirs.gl_pathc; i++) {
			const char *dir = dirs.gl_pathv[i];
			char label[64];

			if (read_attr(dir, "label", label, sizeof(label)) < 0)
				continue;
			if (!strcmp(label, "CPU Core Temperature"))
				pvt.cpu_temp = read_sensor(dir, "temp1_input");
			else if (!strcmp(label, "npu_vdd"))
				pvt.npu_temp = read_sensor(dir, "temp1_input");
			else if (!strcmp(label, "FAN"))
				pvt.fan_speed = read_sensor(dir, "fan1_input");
		}
	}
	globfree(&dirs);
	return pvt;
}

/*
 * Replies carry the request task ID so the BMC can discard stale responses.
 */
static void send_reply(int fd, const struct hfp_message *req,
		       uint8_t result, const uint8_t *data, uint8_t data_len)
{
	struct hfp_message reply;

	memset(&reply, 0, sizeof(reply));
	reply.header = HFP_MAGIC_HEADER;
	reply.task_id = req->task_id;
	reply.msg_type = HFP_MSG_REPLY;
	reply.cmd_type = req->cmd_type;
	reply.cmd_result = result;
	reply.tail = HFP_MAGIC_TAIL;

	if (data && data_len > 0) {
		reply.data_len = data_len;
		memcpy(reply.data, data, data_len);
	}

	reply.checksum = hfp_checksum(&reply);

	if (write_exact(fd, &reply, sizeof(reply)) < 0)
		log_msg(LOG_ERR, "write reply: %s", strerror(errno));
}

/* TIOCOUTQ covers the software queue. A UART with a line-status register
 * can also report when its physical transmitter is empty.
 */
static void drain_power_reply(int fd)
{
	int64_t deadline = monotonic_ms() + 1000;
	int queued, lsr;

	do {
		if (ioctl(fd, TIOCOUTQ, &queued) < 0)
			break;
		if (!queued) {
			if (ioctl(fd, TIOCSERGETLSR, &lsr) < 0) {
				/* One full 267-byte frame takes under 24 ms at 115200 8N1. */
				usleep(25000);
				return;
			}
			if (lsr & TIOCSER_TEMT)
				return;
		}
		usleep(5000);
	} while (monotonic_ms() < deadline);
	log_msg(LOG_WARNING, "power reply did not drain");
}

static void handle_power(int fd, const struct hfp_message *req)
{
	const char *command = req->cmd_type == HFP_CMD_POWER_OFF ? "/sbin/poweroff" : "/sbin/reboot";
	sigset_t block, saved;
	int flags, ret;

	if (req->data_len != 0 || req->cmd_result != 0) {
		send_reply(fd, req, HFP_RESULT_INVALID, NULL, 0);
		return;
	}
	if (req->cmd_type == HFP_CMD_RESTART) {
		char mode[32];
		if (read_attr(SYSFS_ROOT "/kernel/reboot", "mode", mode, sizeof(mode)) < 0 ||
		    strcmp(mode, "cold")) {
			log_msg(LOG_WARNING, "P550 restart requires kernel reboot mode cold");
			send_reply(fd, req, HFP_RESULT_UNSUPPORTED, NULL, 0);
			return;
		}
	}

	/* systemd can stop this service as soon as it accepts the request. Defer
	 * termination until we have returned the actual command result over UART.
	 */
	sigemptyset(&block);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGINT);
	if (sigprocmask(SIG_BLOCK, &block, &saved) < 0) {
		send_reply(fd, req, HFP_RESULT_ERROR, NULL, 0);
		return;
	}
	flags = fcntl(fd, F_GETFL);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		send_reply(fd, req, HFP_RESULT_ERROR, NULL, 0);
	} else {
		log_msg(LOG_INFO, "BMC requested %s", command);
		ret = system(command);
		if (ret != 0)
			log_msg(LOG_ERR, "%s failed (status %d)", command, ret);
		send_reply(fd, req, ret == 0 ? HFP_RESULT_OK : HFP_RESULT_ERROR, NULL, 0);
		drain_power_reply(fd);
		if (fcntl(fd, F_SETFL, flags) < 0)
			log_msg(LOG_ERR, "restoring UART flags: %s", strerror(errno));
	}
	sigprocmask(SIG_SETMASK, &saved, NULL);
}

static void handle_request(int fd, const struct hfp_message *req)
{
	const struct hfp_status status = {
		.signature = HFP_STATUS_SIGNATURE,
		.capabilities = HFP_CAP_OPENSBI_POWER_NOTIFY,
	};
	struct hfp_pvt_info pvt;

	switch (req->cmd_type) {
	case HFP_CMD_BOARD_STATUS:
		send_reply(fd, req, HFP_RESULT_OK, (const uint8_t *)&status, sizeof(status));
		break;
	case HFP_CMD_PVT_INFO:
		pvt = read_pvt();
		send_reply(fd, req, HFP_RESULT_OK, (const uint8_t *)&pvt, sizeof(pvt));
		break;
	case HFP_CMD_POWER_OFF:
	case HFP_CMD_RESTART:
		handle_power(fd, req);
		break;
	default:
		send_reply(fd, req, HFP_RESULT_UNSUPPORTED, NULL, 0);
		break;
	}
}

static void usage(const char *prog)
{
	fprintf(stderr, "Usage: %s [-d device] [-f] [-v]\n", prog);
	fprintf(stderr, "  -d  Serial device (default: /dev/ttyS2)\n");
	fprintf(stderr, "  -f  Foreground mode\n");
	fprintf(stderr, "  -v  Verbose (repeat for more)\n");
	exit(1);
}

int main(int argc, char *argv[])
{
	const char *dev = "/dev/ttyS2";
	int foreground = 0;
	int fd, opt;

	while ((opt = getopt(argc, argv, "d:fvh")) != -1) {
		switch (opt) {
		case 'd':
			dev = optarg;
			break;
		case 'f':
			foreground = 1;
			break;
		case 'v':
			verbose++;
			break;
		default:
			usage(argv[0]);
		}
	}

	if (foreground)
		use_syslog = 0;
	else
		openlog("somd", LOG_PID, LOG_DAEMON);

	fd = serial_open(dev);
	if (fd < 0)
		return 1;

	log_msg(LOG_INFO, "somd started on %s", dev);

	for (;;) {
		struct hfp_message msg;

		if (sync_to_header(fd) < 0)
			break;

		msg.header = HFP_MAGIC_HEADER;
		if (read_exact(fd, (uint8_t *)&msg + 4, sizeof(msg) - 4) < 0) {
			log_msg(LOG_ERR, "read: %s", strerror(errno));
			break;
		}

		if (verbose)
			log_msg(LOG_INFO, "frame: type=0x%02x cmd=0x%02x result=0x%02x len=%d tail=0x%08x task=0x%08x",
				msg.msg_type, msg.cmd_type, msg.cmd_result,
				msg.data_len, msg.tail, msg.task_id);

		if (msg.tail != HFP_MAGIC_TAIL || msg.data_len > HFP_DATA_MAX) {
			log_msg(LOG_WARNING, "invalid SOM frame");
			continue;
		}

		if (hfp_checksum(&msg) != msg.checksum) {
			log_msg(LOG_WARNING, "checksum mismatch: got 0x%02x expected 0x%02x",
				msg.checksum, hfp_checksum(&msg));
			continue;
		}

		if (msg.msg_type == HFP_MSG_REQUEST) {
			if (verbose)
				log_msg(LOG_INFO, "replying to cmd 0x%02x", msg.cmd_type);
			handle_request(fd, &msg);
		}
	}

	log_msg(LOG_INFO, "somd stopping");
	close(fd);

	if (!foreground)
		closelog();

	return 1;
}
