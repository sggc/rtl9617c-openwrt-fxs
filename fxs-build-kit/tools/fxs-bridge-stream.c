// SPDX-License-Identifier: GPL-2.0-only
/*
 * fxs-bridge-stream: TCP-only derivative of rtl9617c-fxs/tools/fxs-bridge.c.
 * Raw mono 8 kHz S16_LE PCM. No SIP, codec or hook-event simulation.
 * Fixes TCP odd-byte loss, FXS short writes and send(EAGAIN) spinning.
 * Each direction has one bounded queue; bytes are removed ONLY after success.
 * Startup buffers 1280 PCM bytes (80 ms) before the first FXS write; once
 * primed, the ordinary nonblocking queue runs without repeated rebuffering.
 * This provides startup headroom, not protection against arbitrary later stalls.
 * Each client starts with empty queues. Disconnect discards that session's queues
 * explicitly (logged); an incomplete final S16 sample is reported, never padded.
 * As in the original TCP mode: tone off + ACTIVE on connect, STANDBY on close.
 * A hardware loopback and all other controls remain the operator's responsibility.
 * Build: cc -std=c99 -O2 -Wall -Wextra fxs-bridge-stream.c -o fxs-bridge-stream
 * Usage: fxs-bridge-stream tcp <port>
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#define FXS_DEV "/dev/fxs0"
#define FXS_IOC_SET_STATE _IOW('F', 2, int)
#define FXS_IOC_SET_TONE _IOW('F', 4, int)
#define QUEUE_CAPACITY 65536U
#define IO_CHUNK 4096U
#define STARTUP_PREBUFFER_BYTES 1280U /* 640 samples / 8000 Hz = 80 ms */

struct queue {
    uint8_t bytes[QUEUE_CAPACITY];
    size_t used;
};

struct counts {
    uint64_t tcp_received;
    uint64_t fxs_written;
    uint64_t fxs_read;
    uint64_t tcp_sent;
    uint64_t short_writes;
    uint64_t would_block;
};

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static size_t minimum(size_t a, size_t b)
{
    return a < b ? a : b;
}

static void consume(struct queue *q, size_t n)
{
    q->used -= n;
    if (q->used)
        memmove(q->bytes, q->bytes + n, q->used);
}

static bool temporary_error(void)
{
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
}

static int serve_client(int client)
{
    struct queue to_fxs = { .used = 0 }, to_tcp = { .used = 0 };
    struct counts c = { 0 };
    int fxs = -1, rc = 0, state = 2, off = 0;
    bool controls_attempted = false;
    bool primed = false;
    size_t startup_buffered_bytes = 0;
    const char *reason = "signal";

    fxs = open(FXS_DEV, O_RDWR | O_NONBLOCK);
    if (fxs < 0) {
        perror("open " FXS_DEV);
        return -1;
    }
    controls_attempted = true;
    if (ioctl(fxs, FXS_IOC_SET_TONE, &off) < 0 ||
        ioctl(fxs, FXS_IOC_SET_STATE, &state) < 0) {
        perror("set FXS tone/ACTIVE");
        reason = "control setup failure";
        rc = -1;
        goto cleanup;
    }
    printf("Client connected -> bounded byte-preserving %s <-> TCP PCM\n", FXS_DEV);
    fflush(stdout);

    while (!g_stop) {
        struct pollfd p[2];
        int pr;
        memset(p, 0, sizeof(p));
        p[0].fd = fxs;
        p[1].fd = client;
        /* Device PCM reads/writes are even-sized; retain one TCP byte until
         * its following byte arrives. No truncation of TCP recv() results. */
        if (QUEUE_CAPACITY - to_tcp.used >= 2)
            p[0].events |= POLLIN;
        /* Do not expose a tiny first TCP fragment to the PCM timer. At the
         * first 80-ms queue threshold, latch primed for this client forever.
         * We do not insert samples or rebuffer later gaps. */
        if (!primed && to_fxs.used >= STARTUP_PREBUFFER_BYTES) {
            primed = true;
            startup_buffered_bytes = to_fxs.used;
        }
        if (primed && to_fxs.used >= 2)
            p[0].events |= POLLOUT;
        if (to_fxs.used < QUEUE_CAPACITY)
            p[1].events |= POLLIN;
        if (to_tcp.used)
            p[1].events |= POLLOUT;
        pr = poll(p, 2, 100);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            perror("poll client");
            reason = "poll failure";
            rc = -1;
            break;
        }
        if (!pr)
            continue;
        if ((p[0].revents | p[1].revents) & POLLNVAL) {
            reason = "invalid descriptor";
            rc = -1;
            break;
        }
        if (p[0].revents & (POLLERR | POLLHUP)) {
            reason = "FXS error/hangup";
            rc = -1;
            break;
        }
        /* Exactly one bounded operation per ready direction, then poll again.
         * EAGAIN never retries in an inner loop. */
        if ((p[1].revents & POLLIN) && to_fxs.used < QUEUE_CAPACITY) {
            size_t room = minimum(QUEUE_CAPACITY - to_fxs.used, IO_CHUNK);
            ssize_t n = recv(client, to_fxs.bytes + to_fxs.used, room, 0);
            if (n > 0) {
                to_fxs.used += (size_t)n;
                c.tcp_received += (uint64_t)n;
            } else if (!n) {
                reason = "TCP peer EOF";
                break;
            } else if (!temporary_error()) {
                perror("TCP recv");
                reason = "TCP receive failure";
                rc = -1;
                break;
            } else {
                c.would_block++;
            }
        }
        if ((p[0].revents & POLLOUT) && primed && to_fxs.used >= 2) {
            size_t want = minimum(to_fxs.used & ~(size_t)1, IO_CHUNK);
            ssize_t n = write(fxs, to_fxs.bytes, want);
            if (n > 0) {
                c.fxs_written += (uint64_t)n;
                consume(&to_fxs, (size_t)n);
                if ((size_t)n < want)
                    c.short_writes++;
                if (n & 1) {
                    reason = "FXS returned odd PCM write count";
                    rc = -1;
                    break;
                }
            } else if (!n) {
                reason = "FXS zero-byte write";
                rc = -1;
                break;
            } else if (!temporary_error()) {
                perror("FXS write");
                reason = "FXS write failure";
                rc = -1;
                break;
            } else {
                c.would_block++;
            }
        }
        if ((p[0].revents & POLLIN) && QUEUE_CAPACITY - to_tcp.used >= 2) {
            size_t room = minimum((QUEUE_CAPACITY - to_tcp.used) & ~(size_t)1, IO_CHUNK);
            ssize_t n = read(fxs, to_tcp.bytes + to_tcp.used, room);
            if (n > 0) {
                to_tcp.used += (size_t)n;
                c.fxs_read += (uint64_t)n;
            } else if (!n) {
                reason = "FXS EOF";
                rc = -1;
                break;
            } else if (!temporary_error()) {
                perror("FXS read");
                reason = "FXS read failure";
                rc = -1;
                break;
            } else {
                c.would_block++;
            }
        }
        if ((p[1].revents & POLLOUT) && to_tcp.used) {
            size_t want = minimum(to_tcp.used, IO_CHUNK);
            ssize_t n = send(client, to_tcp.bytes, want, MSG_NOSIGNAL);
            if (n > 0) {
                c.tcp_sent += (uint64_t)n;
                consume(&to_tcp, (size_t)n);
            } else if (!n) {
                reason = "TCP zero-byte send";
                rc = -1;
                break;
            } else if (!temporary_error()) {
                perror("TCP send");
                reason = "TCP send failure";
                rc = -1;
                break;
            } else {
                c.would_block++;
            }
        }
        if (p[1].revents & (POLLERR | POLLHUP)) {
            reason = "TCP error/hangup";
            break;
        }
    }

cleanup:
    /* Do not let stdout failure or a signal skip restoring the original TCP
     * mode's standby behavior. Preserve rc if control restoration fails. */
    if (controls_attempted) {
        state = 1;
        if (ioctl(fxs, FXS_IOC_SET_STATE, &state) < 0) {
            perror("restore FXS STANDBY");
            rc = -1;
        }
    }
    close(fxs);
    fprintf(stderr,
            "Client ended: %s; tcp_received=%llu fxs_written=%llu "
            "fxs_read=%llu tcp_sent=%llu pending_to_fxs=%zu pending_to_tcp=%zu "
            "short_writes=%llu would_block=%llu incomplete_pcm_byte=%u "
            "startup_prebuffer_bytes=%u startup_buffered_bytes=%zu primed=%u\n",
            reason, (unsigned long long)c.tcp_received,
            (unsigned long long)c.fxs_written, (unsigned long long)c.fxs_read,
            (unsigned long long)c.tcp_sent, to_fxs.used, to_tcp.used,
            (unsigned long long)c.short_writes, (unsigned long long)c.would_block,
            (unsigned int)(to_fxs.used & 1), STARTUP_PREBUFFER_BYTES,
            startup_buffered_bytes, (unsigned int)primed);
    return rc;
}

static int tcp_server(int port)
{
    int srv, one = 1, rc = 0;
    struct sockaddr_in address;
    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    if (setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        nonblocking(srv) < 0) {
        perror("setup listener");
        close(srv);
        return 1;
    }
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&address, sizeof(address)) < 0 || listen(srv, 1) < 0) {
        perror("bind/listen");
        close(srv);
        return 1;
    }
    printf("fxs-bridge-stream TCP PCM listening on 0.0.0.0:%d (8kHz S16_LE mono)\n", port);
    fflush(stdout);
    while (!g_stop) {
        struct pollfd p = { .fd = srv, .events = POLLIN };
        int ready = poll(&p, 1, 100);
        int client;
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            perror("poll listener");
            rc = 1;
            break;
        }
        if (!ready)
            continue;
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fprintf(stderr, "Listener poll error\n");
            rc = 1;
            break;
        }
        if (!(p.revents & POLLIN))
            continue;
        client = accept(srv, NULL, NULL);
        if (client < 0) {
            if (temporary_error())
                continue;
            perror("accept");
            rc = 1;
            break;
        }
        if (nonblocking(client) < 0 ||
            setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) < 0) {
            perror("setup client");
            close(client);
            continue;
        }
        /* Queues and counters are automatic locals in serve_client: no bytes
         * from a prior TCP session can leak into the next session. */
        if (serve_client(client) < 0)
            fprintf(stderr, "Client failed; restored standby was attempted\n");
        close(client);
    }
    close(srv);
    return rc;
}

int main(int argc, char **argv)
{
    char *end;
    long port;
    struct sigaction action;
    if (argc != 3 || strcmp(argv[1], "tcp")) {
        fprintf(stderr, "Usage: %s tcp <port>\n", argv[0]);
        return 2;
    }
    errno = 0;
    port = strtol(argv[2], &end, 10);
    if (errno || *end || port < 1 || port > 65535) {
        fprintf(stderr, "Invalid TCP port\n");
        return 2;
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_sig;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0) {
        perror("sigaction");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    return tcp_server((int)port);
}
