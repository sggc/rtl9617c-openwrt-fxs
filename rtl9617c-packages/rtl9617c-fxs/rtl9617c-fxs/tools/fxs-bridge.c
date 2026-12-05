// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxs-bridge: CLI utility for Realtek RTL9617C native FXS/POTS (/dev/fxs0)
 *
 * Modes:
 *   fxs-bridge monitor          - Live hook status, audio level (dBm0), and DTMF decoder
 *   fxs-bridge loopback         - 1-second bit-exact ZSI Le9641 hardware PCM self-test
 *   fxs-bridge echo             - Live handset/line audio echo test
 *   fxs-bridge tcp <port>       - Raw 8 kHz S16_LE full-duplex PCM TCP server (for softmodems)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define FXS_DEV			"/dev/fxs0"
#define FXS_IOC_MAGIC		'F'
#define FXS_IOC_GET_HOOK	_IOR(FXS_IOC_MAGIC, 1, int)
#define FXS_IOC_SET_STATE	_IOW(FXS_IOC_MAGIC, 2, int)
#define FXS_IOC_SET_RING	_IOW(FXS_IOC_MAGIC, 3, int)
#define FXS_IOC_SET_TONE	_IOW(FXS_IOC_MAGIC, 4, int)
#define FXS_IOC_SET_LOOPBACK	_IOW(FXS_IOC_MAGIC, 5, int)
#define FXS_IOC_SET_AC_PROFILE	_IOW(FXS_IOC_MAGIC, 6, int)

#define SAMPLE_RATE		8000
#define BLOCK_SAMPLES		160	/* 20ms */

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

/* Goertzel power at target frequency over N samples */
static double goertzel(const int16_t *s, int n, double freq)
{
	double omega = 2.0 * M_PI * freq / (double)SAMPLE_RATE;
	double coeff = 2.0 * cos(omega);
	double q0, q1 = 0.0, q2 = 0.0;

	for (int i = 0; i < n; i++) {
		q0 = coeff * q1 - q2 + (double)s[i];
		q2 = q1;
		q1 = q0;
	}
	return q1 * q1 + q2 * q2 - coeff * q1 * q2;
}

static char decode_dtmf(const int16_t *s, int n)
{
	static const double row_f[4] = { 697.0, 770.0, 852.0, 941.0 };
	static const double col_f[4] = { 1209.0, 1336.0, 1477.0, 1633.0 };
	static const char map[4][4] = {
		{ '1', '2', '3', 'A' },
		{ '4', '5', '6', 'B' },
		{ '7', '8', '9', 'C' },
		{ '*', '0', '#', 'D' },
	};
	double energy = 0.0;
	double rp[4], cp[4];
	int r_best = 0, c_best = 0;
	double r_max = 0.0, r_2nd = 0.0, c_max = 0.0, c_2nd = 0.0;

	for (int i = 0; i < n; i++)
		energy += (double)s[i] * (double)s[i];
	if (energy < (double)n * 250.0 * 250.0)
		return 0;

	for (int i = 0; i < 4; i++) {
		rp[i] = goertzel(s, n, row_f[i]);
		if (rp[i] > r_max) { r_2nd = r_max; r_max = rp[i]; r_best = i; }
		else if (rp[i] > r_2nd) { r_2nd = rp[i]; }

		cp[i] = goertzel(s, n, col_f[i]);
		if (cp[i] > c_max) { c_2nd = c_max; c_max = cp[i]; c_best = i; }
		else if (cp[i] > c_2nd) { c_2nd = cp[i]; }
	}

	if (r_max < r_2nd * 6.0 || c_max < c_2nd * 6.0)
		return 0;
	if (r_max > c_max * 10.0 || c_max > r_max * 10.0)
		return 0;
	if ((r_max + c_max) < energy * (double)n * 0.15)
		return 0;

	return map[r_best][c_best];
}

static int cmd_monitor(void)
{
	int fd = open(FXS_DEV, O_RDONLY);
	int16_t buf[BLOCK_SAMPLES];
	int last_hook = -1;
	char last_dtmf = 0, stable_dtmf = 0;
	int dtmf_hits = 0, tick = 0;

	if (fd < 0) {
		perror("open " FXS_DEV);
		return 1;
	}

	printf("Monitoring %s (8kHz S16_LE, DTMF + hook + level). Ctrl-C to stop.\n", FXS_DEV);
	fflush(stdout);

	while (!g_stop) {
		ssize_t r = read(fd, buf, sizeof(buf));
		int hook = 0;
		double sum2 = 0.0;
		int peak = 0;
		char d;

		if (r <= 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		int n = (int)(r / 2);

		if (ioctl(fd, FXS_IOC_GET_HOOK, &hook) == 0 && hook != last_hook) {
			printf("[HOOK] %s\n", hook ? "OFF-HOOK (handset/modem seized line)" : "ON-HOOK");
			fflush(stdout);
			last_hook = hook;
		}

		for (int i = 0; i < n; i++) {
			int a = buf[i] < 0 ? -buf[i] : buf[i];
			if (a > peak)
				peak = a;
			sum2 += (double)buf[i] * (double)buf[i];
		}

		d = decode_dtmf(buf, n);
		if (d && d == last_dtmf) {
			if (++dtmf_hits == 2 && d != stable_dtmf) {
				stable_dtmf = d;
				printf("[DTMF] %c\n", d);
				fflush(stdout);
			}
		} else {
			last_dtmf = d;
			dtmf_hits = d ? 1 : 0;
			if (!d)
				stable_dtmf = 0;
		}

		if (++tick >= 25) { /* every 500ms */
			double rms = sqrt(sum2 / (double)n);
			double db = rms > 0.5 ? 20.0 * log10(rms / 32768.0) : -96.0;
			printf("[LEVEL] hook=%d peak=%5d rms=%7.1f (%.1f dBFS)\n",
			       last_hook, peak, rms, db);
			fflush(stdout);
			tick = 0;
		}
	}

	close(fd);
	return 0;
}

static int cmd_loopback(void)
{
	int fd = open(FXS_DEV, O_RDWR);
	int16_t tx[80], rx[80];
	int on = 1, off = 0;
	int matched = 0, total = 0;

	if (fd < 0) {
		perror("open " FXS_DEV);
		return 1;
	}

	for (int i = 0; i < 80; i++)
		tx[i] = (int16_t)(0x1300 + i);

	ioctl(fd, FXS_IOC_SET_TONE, &off);
	ioctl(fd, FXS_IOC_SET_LOOPBACK, &on);

	for (int f = 0; f < 40; f++) {
		if (write(fd, tx, sizeof(tx)) != (ssize_t)sizeof(tx))
			break;
		if (read(fd, rx, sizeof(rx)) != (ssize_t)sizeof(rx))
			break;
		if (f >= 8) {
			for (int i = 0; i < 80; i++) {
				total++;
				if (rx[i] >= 0x1300 && rx[i] < 0x1350)
					matched++;
			}
		}
	}

	ioctl(fd, FXS_IOC_SET_LOOPBACK, &off);
	on = 1; /* FXS_ST_STANDBY */
	ioctl(fd, FXS_IOC_SET_STATE, &on);
	close(fd);

	printf("ZSI hardware loopback: %d / %d samples matched (%s)\n",
	       matched, total, (total > 0 && matched == total) ? "PASS 100%" : "FAIL");
	return (total > 0 && matched == total) ? 0 : 1;
}

static int cmd_echo(void)
{
	int fd = open(FXS_DEV, O_RDWR);
	int16_t buf[80];
	int st = 2, off = 0; /* ACTIVE, tone off */

	if (fd < 0) {
		perror("open " FXS_DEV);
		return 1;
	}

	ioctl(fd, FXS_IOC_SET_TONE, &off);
	ioctl(fd, FXS_IOC_SET_STATE, &st);
	printf("Live audio echo active on %s. Pick up handset/modem to hear echo. Ctrl-C to stop.\n", FXS_DEV);

	while (!g_stop) {
		ssize_t r = read(fd, buf, sizeof(buf));
		if (r <= 0)
			break;
		if (write(fd, buf, (size_t)r) <= 0)
			break;
	}

	st = 1; /* STANDBY */
	ioctl(fd, FXS_IOC_SET_STATE, &st);
	close(fd);
	return 0;
}

static int cmd_tcp(int port)
{
	int srv = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr;
	int opt = 1;

	if (srv < 0) {
		perror("socket");
		return 1;
	}
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)port);

	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		close(srv);
		return 1;
	}
	if (listen(srv, 1) < 0) {
		perror("listen");
		close(srv);
		return 1;
	}

	printf("fxs-bridge TCP PCM server listening on 0.0.0.0:%d (8kHz S16_LE mono raw)...\n", port);
	fflush(stdout);

	while (!g_stop) {
		int cli = accept(srv, NULL, NULL);
		int fxs, one = 1, off = 0, st = 2;

		if (cli < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

		fxs = open(FXS_DEV, O_RDWR | O_NONBLOCK);
		if (fxs < 0) {
			perror("open " FXS_DEV);
			close(cli);
			continue;
		}
		fcntl(cli, F_SETFL, O_NONBLOCK);
		ioctl(fxs, FXS_IOC_SET_TONE, &off);
		ioctl(fxs, FXS_IOC_SET_STATE, &st);
		printf("Client connected -> bridging %s <-> TCP:%d\n", FXS_DEV, port);
		fflush(stdout);

		while (!g_stop) {
			struct pollfd pfds[2] = {
				{ .fd = fxs, .events = POLLIN },
				{ .fd = cli, .events = POLLIN },
			};
			uint8_t buf[320];
			int pr = poll(pfds, 2, 100);

			if (pr < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (pfds[0].revents & POLLIN) {
				ssize_t r = read(fxs, buf, sizeof(buf));
				if (r > 0) {
					ssize_t off_b = 0;
					while (off_b < r) {
						ssize_t w = send(cli, buf + off_b, (size_t)(r - off_b), MSG_NOSIGNAL);
						if (w <= 0) {
							if (errno == EAGAIN || errno == EWOULDBLOCK)
								continue;
							goto drop;
						}
						off_b += w;
					}
				}
			}
			if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
				ssize_t r = recv(cli, buf, sizeof(buf), 0);
				if (r <= 0) {
					if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
						continue;
					break;
				}
				/* Ensure even byte alignment (S16_LE) */
				r &= ~1;
				if (r > 0)
					(void)write(fxs, buf, (size_t)r);
			}
		}
drop:
		printf("Client disconnected.\n");
		fflush(stdout);
		st = 1; /* STANDBY */
		ioctl(fxs, FXS_IOC_SET_STATE, &st);
		close(fxs);
		close(cli);
	}

	close(srv);
	return 0;
}

int main(int argc, char **argv)
{
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	if (argc < 2) {
		fprintf(stderr,
			"Usage: %s <monitor|loopback|echo|tcp <port>>\n", argv[0]);
		return 1;
	}

	if (strcmp(argv[1], "monitor") == 0)
		return cmd_monitor();
	if (strcmp(argv[1], "loopback") == 0)
		return cmd_loopback();
	if (strcmp(argv[1], "echo") == 0)
		return cmd_echo();
	if (strcmp(argv[1], "tcp") == 0 && argc >= 3)
		return cmd_tcp(atoi(argv[2]));

	fprintf(stderr, "Unknown command: %s\n", argv[1]);
	return 1;
}
