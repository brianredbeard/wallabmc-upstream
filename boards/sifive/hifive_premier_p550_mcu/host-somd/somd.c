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
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <termios.h>
#include <unistd.h>

#include "hfp_protocol.h"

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

static int write_exact(int fd, const void *buf, size_t len)
{
	size_t pos = 0;
	const uint8_t *p = buf;

	while (pos < len) {
		ssize_t n = write(fd, p + pos, len - pos);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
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

static int read_thermal(const char *path)
{
	FILE *f;
	int val = -1;

	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%d", &val) != 1)
		val = -1;
	fclose(f);
	return val;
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

static void handle_request(int fd, const struct hfp_message *req)
{
	const struct hfp_status status = {
		.signature = HFP_STATUS_SIGNATURE,
		.capabilities = HFP_CAP_OPENSBI_POWER_NOTIFY,
	};
	struct hfp_pvt_info pvt;
	const char *command;
	int ret;

	switch (req->cmd_type) {
	case HFP_CMD_BOARD_STATUS:
		send_reply(fd, req, HFP_RESULT_OK, (const uint8_t *)&status, sizeof(status));
		break;
	case HFP_CMD_PVT_INFO:
		pvt.cpu_temp = read_thermal("/sys/class/thermal/thermal_zone0/temp");
		pvt.npu_temp = read_thermal("/sys/class/thermal/thermal_zone1/temp");
		pvt.fan_speed = -1;
		send_reply(fd, req, HFP_RESULT_OK, (const uint8_t *)&pvt, sizeof(pvt));
		break;
	case HFP_CMD_POWER_OFF:
	case HFP_CMD_RESTART:
		command = req->cmd_type == HFP_CMD_POWER_OFF ? "/sbin/poweroff" : "/sbin/reboot";
		log_msg(LOG_INFO, "BMC requested %s", command);
		ret = system(command);
		if (ret != 0)
			log_msg(LOG_ERR, "%s failed (status %d)", command, ret);

		/* Only OpenSBI can notify the BMC that the OS has actually stopped. */
		send_reply(fd, req, ret == 0 ? HFP_RESULT_OK : HFP_RESULT_ERROR, NULL, 0);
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
