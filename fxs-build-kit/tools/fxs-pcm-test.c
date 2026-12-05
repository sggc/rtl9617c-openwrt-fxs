/* SPDX-License-Identifier: GPL-2.0-only
 * /dev/fxs0 digital PCM evidence collector, not an analog/handset test.
 * Build: $CC -std=c11 -O2 -Wall -Wextra -Werror fxs-pcm-test.c -o fxs-pcm-test
 * Run with exclusive use of FXS/ALSA: fxs-pcm-test NEW_OUTPUT_DIR [seconds 1..30]
 * Requires the reviewed rtl9617c-fxs ABI and readable matching sysfs attributes.
 * No ringing command is issued. SIGINT/SIGTERM/SIGHUP request bounded cleanup;
 * SIGKILL, process/power loss and a stuck kernel ioctl cannot be recovered here.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RATE 8000U
#define SEED UINT32_C(0x6d2b79f5)
#define SYSFS "/sys/class/fxs/fxs0"
#define DEV "/dev/fxs0"
#define IOC_STATE _IOW('F', 2, int)
#define IOC_RING _IOW('F', 3, int)
#define IOC_TONE _IOW('F', 4, int)
#define IOC_LOOP _IOW('F', 5, int)
#define IOC_HOOK _IOR('F', 1, int)
#define TAIL_MS 1500

static volatile sig_atomic_t stopped;
static const char *const states[] = {"disconnect", "standby", "active", "polrev", "ring"};
static const char *const tones[] = {"off", "dial", "us_dial", "jp_dial", "busy", "ringback", "ced", "1khz"};
struct snapshot { int state, tone, ring, loop, automatic; };
struct evidence {
    int fd, error, restore_errors, changed, snapshot_ok, restored, capture_complete;
    int ioctl_errors, short_reads, short_writes, read_eagain, write_eagain, polls;
    size_t tx_bytes, rx_bytes, target_bytes, rx_cap;
    unsigned seconds;
    int64_t started, ended;
    char reason[160], before[2048], after[2048];
    struct snapshot original, final;
};
static void on_signal(int sig) { stopped = sig; }
static int64_t now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void fail(struct evidence *e, const char *what) {
    if (!e->error) {
        e->error = 1;
        snprintf(e->reason, sizeof(e->reason), "%s (errno=%d)", what, errno);
    }
}
static int attr(const char *name, char *buf, size_t cap) {
    char path[256];
    int fd, saved;
    ssize_t n;
    if (snprintf(path, sizeof(path), SYSFS "/%s", name) >= (int)sizeof(path)) return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    do { n = read(fd, buf, cap - 1); } while (n < 0 && errno == EINTR && !stopped);
    saved = errno;
    if (close(fd) && n >= 0) return -1;
    errno = saved;
    if (n <= 0 || (size_t)n >= cap - 1) { errno = EIO; return -1; }
    buf[n] = '\0';
    while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = '\0';
    return 0;
}
static int mapped(const char *name, const char *const *map, size_t count, int *value) {
    char b[80];
    size_t i;
    if (attr(name, b, sizeof(b))) return -1;
    for (i = 0; i < count; ++i) if (!strcmp(b, map[i])) { *value = (int)i; return 0; }
    errno = EINVAL; return -1;
}
static int integer(const char *name, int maximum, int *value) {
    char b[80], *end;
    long v;
    if (attr(name, b, sizeof(b))) return -1;
    errno = 0; v = strtol(b, &end, 10);
    if (errno || !*b || *end || v < 0 || v > maximum) { errno = EINVAL; return -1; }
    *value = (int)v; return 0;
}
static int snapshot(struct snapshot *s) {
    return mapped("state", states, 5, &s->state) || mapped("tone", tones, 8, &s->tone) ||
           integer("ring", 2, &s->ring) || integer("loopback", 1, &s->loop) ||
           integer("auto_mode", 1, &s->automatic);
}
static int same(const struct snapshot *a, const struct snapshot *b) {
    return a->state == b->state && a->tone == b->tone && a->ring == b->ring &&
           a->loop == b->loop && a->automatic == b->automatic;
}
static int set_auto(int value) {
    int fd, ret, saved;
    const char text[2] = {(char)('0' + value), '\n'};
    fd = open(SYSFS "/auto_mode", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    /* sysfs writes are a single complete attribute transaction; never retry a short write. */
    ret = write(fd, text, sizeof(text)) == (ssize_t)sizeof(text) ? 0 : -1;
    saved = errno;
    if (close(fd)) ret = -1;
    if (ret) errno = saved ? saved : EIO;
    return ret;
}
static int control(struct evidence *e, unsigned long request, int value, int restoring) {
    int ret = ioctl(e->fd, request, &value);
    if (ret < 0) {
        ++e->ioctl_errors;
        if (restoring) ++e->restore_errors;
        else fail(e, "ioctl failed");
    }
    return ret;
}
static void generate(uint8_t *b, size_t samples) {
    uint32_t x = SEED;
    size_t i;
    for (i = 0; i < samples; ++i) {
        uint16_t v;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        v = (uint16_t)(int16_t)((int)(x % 8191U) - 4095);
        b[i*2] = (uint8_t)v; b[i*2+1] = (uint8_t)(v >> 8);
    }
}
static void json_string(FILE *f, const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    fputc('"', f);
    for (; *p; ++p) {
        if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
        else if (*p < 32) fprintf(f, "\\u%04x", (unsigned)*p);
        else fputc(*p, f);
    }
    fputc('"', f);
}
static void json_snapshot(FILE *f, const struct snapshot *s) {
    fprintf(f, "{\"state\":%d,\"tone\":%d,\"ring\":%d,\"loopback\":%d,\"auto_mode\":%d}",
            s->state, s->tone, s->ring, s->loop, s->automatic);
}
static int output_file(int dir, const char *name, const void *data, size_t count) {
    const uint8_t *b = data;
    size_t done = 0;
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    while (done < count) {
        ssize_t n = write(fd, b + done, count - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        done += (size_t)n;
    }
    return close(fd);
}
static void cleanup(struct evidence *e, uint8_t *rx) {
    int64_t deadline = now_ms() + TAIL_MS;
    /* Error/signal exits may leave <=8191 samples in TX FIFO. Keep loopback and
     * tone-off while allowing a bounded 1.5s drain. There is no FIFO-flush ioctl;
     * this is best effort, not proof of FIFO empty under a stalled PCM engine. */
    if (e->changed && (e->error || stopped)) {
        while (now_ms() >= 0 && now_ms() < deadline) {
            struct pollfd p = {e->fd, POLLIN, 0};
            uint8_t discard[640];
            int n = poll(&p, 1, 20);
            if (n < 0 && errno != EINTR) break;
            if (n > 0 && (p.revents & POLLIN)) {
                ssize_t r = read(e->fd, discard, sizeof(discard));
                if (r <= 0 && errno != EAGAIN && errno != EINTR) break;
                /* Retain tail evidence if there is room. */
                if (r > 0 && e->rx_bytes + (size_t)r <= e->rx_cap) {
                    memcpy(rx + e->rx_bytes, discard, (size_t)r); e->rx_bytes += (size_t)r;
                }
            }
        }
    }
    if (e->snapshot_ok && e->changed) {
        /* Restore loopback before state: enabling it can force state=active.
         * Initial ring!=0/state=ring was refused, so every ring command is OFF. */
        control(e, IOC_TONE, 0, 1);
        control(e, IOC_RING, 0, 1);
        control(e, IOC_LOOP, e->original.loop, 1);
        control(e, IOC_STATE, e->original.state, 1);
        control(e, IOC_TONE, e->original.tone, 1);
        if (set_auto(e->original.automatic)) ++e->restore_errors;
        if (snapshot(&e->final) || !same(&e->original, &e->final)) ++e->restore_errors;
        e->restored = e->restore_errors == 0;
    }
}
int main(int argc, char **argv) {
    struct evidence e = {.fd = -1};
    struct sigaction action;
    struct snapshot configured;
    uint8_t *tx = NULL, *rx = NULL;
    uint16_t endian = 1;
    int dir = -1, rc = 1, hook = -1;
    int64_t deadline = 0, tail_deadline = -1, next_hook = 0;
    char *end;
    long duration = 3;
    if (argc < 2 || argc > 3) { fprintf(stderr, "Usage: %s NEW_OUTPUT_DIR [seconds 1..30]\n", argv[0]); return 2; }
    if (argc == 3) {
        errno = 0; duration = strtol(argv[2], &end, 10);
        if (errno || !*argv[2] || *end || duration < 1 || duration > 30) return 2;
    }
    if (*(uint8_t *)&endian != 1) { fprintf(stderr, "This driver ABI requires a little-endian host.\n"); return 2; }
    e.seconds = (unsigned)duration; e.target_bytes = (size_t)duration * RATE * 2;
    e.rx_cap = ((size_t)duration + 6) * RATE * 2;
    if (mkdir(argv[1], 0700)) { perror("create new evidence directory"); return 1; }
    dir = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) { perror("open evidence directory"); return 1; }
    memset(&action, 0, sizeof(action)); action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL) ||
        sigaction(SIGHUP, &action, NULL)) { fail(&e, "install signal handlers"); goto done; }
    tx = malloc(e.target_bytes); rx = malloc(e.rx_cap);
    if (!tx || !rx) { fail(&e, "allocate bounded evidence buffers"); goto done; }
    generate(tx, e.target_bytes / 2);
    if (snapshot(&e.original)) { fail(&e, "read original sysfs controls"); goto done; }
    e.snapshot_ok = 1;
    if (e.original.ring || e.original.state >= 2 || e.original.tone || e.original.loop) {
        errno = EBUSY; fail(&e, "refuse non-idle state/tone/ring/loopback"); goto done;
    }
    e.fd = open(DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (e.fd < 0) { fail(&e, "open " DEV); goto done; }
    if (flock(e.fd, LOCK_EX | LOCK_NB)) { fail(&e, "advisory exclusive device lock"); goto done; }
    if (ioctl(e.fd, IOC_HOOK, &hook) < 0) { ++e.ioctl_errors; fail(&e, "read initial hook"); goto done; }
    if (hook) { errno = EBUSY; fail(&e, "refuse off-hook line"); goto done; }
    if (stopped) { errno = EINTR; fail(&e, "signal before setup"); goto done; }
    e.changed = 1; /* even failed setup attempts require restoration */
    if (set_auto(0)) { fail(&e, "disable automatic hook control"); goto done; }
    if (control(&e, IOC_RING, 0, 0) || control(&e, IOC_TONE, 0, 0) || control(&e, IOC_LOOP, 1, 0)) goto done;
    if (snapshot(&configured) || configured.state != 2 || configured.ring || configured.tone ||
        configured.loop != 1 || configured.automatic) { errno = EIO; fail(&e, "sysfs did not confirm loopback setup"); goto done; }
    if (attr("stats", e.before, sizeof(e.before))) { fail(&e, "read initial stats"); goto done; }
    e.started = now_ms();
    if (e.started < 0) { fail(&e, "monotonic clock"); goto done; }
    deadline = e.started + ((int64_t)duration + 4) * 1000;
    next_hook = e.started;
    while (!stopped && !e.error) {
        struct pollfd p;
        int64_t now = now_ms();
        int ready;
        if (now < 0) { fail(&e, "monotonic clock"); break; }
        if (now >= deadline) { errno = ETIMEDOUT; fail(&e, "overall PCM deadline"); break; }
        if (tail_deadline >= 0 && now >= tail_deadline) { e.capture_complete = 1; break; }
        if (now >= next_hook) {
            if (ioctl(e.fd, IOC_HOOK, &hook) < 0) { ++e.ioctl_errors; fail(&e, "read streaming hook"); break; }
            if (hook) { errno = EBUSY; fail(&e, "line went off hook"); break; }
            next_hook = now + 100;
        }
        p.fd = e.fd; p.events = POLLIN | (e.tx_bytes < e.target_bytes ? POLLOUT : 0); p.revents = 0;
        ready = poll(&p, 1, 20); ++e.polls;
        if (ready < 0) { if (errno == EINTR) continue; fail(&e, "PCM poll"); break; }
        if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) { errno = EIO; fail(&e, "PCM poll error/hangup"); break; }
        /* Service RX before TX, one bounded call per direction per iteration. */
        if (p.revents & POLLIN) {
            uint8_t b[640];
            ssize_t n = read(e.fd, b, sizeof(b));
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) ++e.read_eagain;
                else if (errno != EINTR) fail(&e, "PCM read");
            } else if (!n || (n & 1)) { errno = EIO; fail(&e, "zero/odd PCM read"); }
            else if (e.rx_bytes + (size_t)n > e.rx_cap) { errno = EOVERFLOW; fail(&e, "RX evidence cap"); }
            else { memcpy(rx + e.rx_bytes, b, (size_t)n); e.rx_bytes += (size_t)n; if (n < (ssize_t)sizeof(b)) ++e.short_reads; }
        }
        if (!e.error && !stopped && (p.revents & POLLOUT) && e.tx_bytes < e.target_bytes) {
            size_t want = e.target_bytes - e.tx_bytes;
            ssize_t n;
            if (want > 320) want = 320;
            n = write(e.fd, tx + e.tx_bytes, want);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) ++e.write_eagain;
                else if (errno != EINTR) fail(&e, "PCM write");
            } else if (!n || (n & 1) || (size_t)n > want) { errno = EIO; fail(&e, "zero/odd/oversize PCM write"); }
            else { e.tx_bytes += (size_t)n; if ((size_t)n < want) ++e.short_writes; }
            if (e.tx_bytes == e.target_bytes) tail_deadline = now_ms() + TAIL_MS;
        }
    }
    if (stopped) { errno = EINTR; fail(&e, "signal requested stop"); }
    if (attr("stats", e.after, sizeof(e.after))) fail(&e, "read final streaming stats");
    e.ended = now_ms();
done:
    if (e.fd >= 0) {
        cleanup(&e, rx);
        if (close(e.fd)) fail(&e, "close device");
    }
    if (output_file(dir, "tx.s16le", tx, e.tx_bytes) || output_file(dir, "rx.s16le", rx, e.rx_bytes)) fail(&e, "save raw evidence");
    if (e.error || !e.restored || e.tx_bytes != e.target_bytes) e.capture_complete = 0;
    {
        int summary = openat(dir, "summary.json", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        FILE *f = summary < 0 ? NULL : fdopen(summary, "w");
        if (!f) { if (summary >= 0) close(summary); perror("save summary"); }
        else {
            fprintf(f, "{\n\"schema\":1,\n\"tool\":\"fxs-pcm-test\",\n\"status\":\"%s\",\n", e.capture_complete ? "CAPTURED_REQUIRES_VERIFICATION" : "CAPTURE_FAILED");
            fprintf(f, "\"capture_complete\":%s,\n\"sample_rate\":8000,\n\"format\":\"S16_LE mono\",\n\"sequence\":\"xorshift32-mod8191-minus4095-v1\",\n\"seed\":%" PRIu32 ",\n", e.capture_complete ? "true" : "false", SEED);
            fprintf(f, "\"requested_samples\":%zu,\n\"tx_samples\":%zu,\n\"rx_samples\":%zu,\n\"requested_seconds\":%u,\n\"stream_elapsed_ms\":%" PRId64 ",\n", e.target_bytes/2, e.tx_bytes/2, e.rx_bytes/2, e.seconds, e.ended > e.started ? e.ended-e.started : 0);
            fprintf(f, "\"signal\":%d,\n\"capture_error\":%d,\n\"ioctl_errors\":%d,\n\"restore_errors\":%d,\n\"restored\":%s,\n\"short_reads\":%d,\n\"short_writes\":%d,\n\"read_eagain\":%d,\n\"write_eagain\":%d,\n\"poll_calls\":%d,\n", (int)stopped, e.error, e.ioctl_errors, e.restore_errors, e.restored ? "true" : "false", e.short_reads, e.short_writes, e.read_eagain, e.write_eagain, e.polls);
            fprintf(f, "\"error\":"); json_string(f, e.reason);
            fprintf(f, ",\n\"original_controls\":"); if (e.snapshot_ok) json_snapshot(f, &e.original); else fputs("null", f);
            fprintf(f, ",\n\"final_controls\":"); if (e.restored) json_snapshot(f, &e.final); else fputs("null", f);
            fprintf(f, ",\n\"stats_before\":"); json_string(f, e.before);
            fprintf(f, ",\n\"stats_after\":"); json_string(f, e.after);
            fputs(",\n\"boundaries\":[\"Offline verifier required; collector never declares loopback PASS\",\"Advisory flock does not exclude uncooperative FXS or ALSA users\",\"TX file records accepted writes, not measured physical transmission\",\"Sysfs/ioctl confirm driver state, not independent SLIC register readback\",\"Deadlines bound userspace poll loops, not a hung kernel call\",\"No analog, voltage, handset, ringing, H.248 or operator validation\",\"Error cleanup drains FIFO for 1.5s best effort; no flush ioctl exists\",\"Restoration cannot survive SIGKILL or power loss\"]\n}\n", f);
            if (ferror(f)) { e.error = 1; }
            if (fclose(f)) e.error = 1;
            if (e.capture_complete && !e.error) rc = 0;
        }
    }
    free(tx); free(rx);
    if (close(dir)) rc = 1;
    fprintf(stderr, "%s: %s; run verify-pcm.py on the evidence directory\n", rc ? "capture failed" : "capture saved", e.reason[0] ? e.reason : "no PCM verdict from collector");
    return rc;
}
