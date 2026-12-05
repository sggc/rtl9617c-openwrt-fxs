/* SPDX-License-Identifier: GPL-2.0-only
 * Raw ALSA UAPI evidence collector. No libasound; audio uses only pcmC0D0p/c.
 * Build: aarch64-linux-gnu-gcc -static -std=c11 -O2 -Wall -Wextra -Werror
 *        fxs-alsa-test.c -o fxs-alsa-test
 * Run: fxs-alsa-test NEW_DIRECTORY [--seconds 1..600]
 * Requires exclusive FXS/ALSA use. No ringing. Signal cleanup is best effort;
 * SIGKILL, power loss and stuck kernel calls cannot be recovered in userspace.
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
#include <sound/asound.h>

#define RATE 8000U
#define PERIOD 160U
#define PERIODS 16U
#define BUFFER (PERIOD * PERIODS)
#define SEED UINT32_C(0x6d2b79f5)
#define SYSFS "/sys/class/fxs/fxs0"
#define PLAY "/dev/snd/pcmC0D0p"
#define REC "/dev/snd/pcmC0D0c"
#define HOOK _IOR('F', 1, int)
#define STATE _IOW('F', 2, int)
#define RING _IOW('F', 3, int)
#define TONE _IOW('F', 4, int)
#define LOOP _IOW('F', 5, int)

static volatile sig_atomic_t stop_signal;
static const char *const states[] = {"disconnect", "standby", "active", "polrev", "ring"};
static const char *const tones[] = {"off", "dial", "us_dial", "jp_dial", "busy", "ringback", "ced", "1khz"};
struct controls { int state, tone, ring, loop, automatic; };
struct run {
    int control, playback, capture, lock, dir;
    int error, error_number, xruns, ioctl_errors, restore_errors;
    int changed, snapshot_ok, restored, complete, negative_checks;
    unsigned seconds, polls, read_eagain, write_eagain, short_reads, short_writes;
    size_t target, tx_frames, rx_frames, rx_target, silence_frames;
    int64_t started, ended;
    char reason[160], before[2048], after[2048];
    struct controls original, final;
};
static void signal_stop(int sig) { stop_signal = sig; }
static int64_t ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void fail(struct run *r, const char *reason) {
    if (!r->error) {
        r->error = 1; r->error_number = errno;
        snprintf(r->reason, sizeof(r->reason), "%s", reason);
    }
}
static int attr(const char *name, char *buf, size_t cap) {
    char path[256]; ssize_t n; int fd, saved;
    if (snprintf(path, sizeof(path), SYSFS "/%s", name) >= (int)sizeof(path)) { errno = EINVAL; return -1; }
    fd = open(path, O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    do { n = read(fd, buf, cap - 1); } while (n < 0 && errno == EINTR && !stop_signal);
    saved = errno; close(fd); errno = saved;
    if (n <= 0 || (size_t)n >= cap - 1) { errno = EIO; return -1; }
    buf[n] = 0;
    while (n && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = 0;
    return 0;
}
static int number(const char *name, int max, int *out) {
    char b[80], *end; long v;
    if (attr(name, b, sizeof(b))) return -1;
    errno = 0; v = strtol(b, &end, 10);
    if (errno || !*b || *end || v < 0 || v > max) { errno = EINVAL; return -1; }
    *out = (int)v; return 0;
}
static int mapped(const char *name, const char *const *map, size_t count, int *out) {
    char b[80]; size_t i;
    if (attr(name, b, sizeof(b))) return -1;
    for (i = 0; i < count; i++) if (!strcmp(b, map[i])) { *out = (int)i; return 0; }
    errno = EINVAL; return -1;
}
static int snapshot(struct controls *c) {
    return mapped("state", states, 5, &c->state) || mapped("tone", tones, 8, &c->tone) ||
        number("ring", 2, &c->ring) || number("loopback", 1, &c->loop) || number("auto_mode", 1, &c->automatic);
}
static int equal(const struct controls *a, const struct controls *b) {
    return a->state == b->state && a->tone == b->tone && a->ring == b->ring &&
        a->loop == b->loop && a->automatic == b->automatic;
}
static int automatic(int value) {
    const char text[2] = {(char)('0' + value), '\n'};
    int fd = open(SYSFS "/auto_mode", O_WRONLY | O_CLOEXEC), rc, saved;
    if (fd < 0) return -1;
    rc = write(fd, text, 2) == 2 ? 0 : -1; saved = errno;
    if (close(fd)) rc = -1;
    if (rc) errno = saved ? saved : EIO;
    return rc;
}
static int ctl(struct run *r, unsigned long request, int value, int restore) {
    int rc = ioctl(r->control, request, &value);
    if (rc < 0) {
        r->ioctl_errors++;
        if (restore) r->restore_errors++; else fail(r, "FXS control ioctl");
    }
    return rc;
}
static void params_any(struct snd_pcm_hw_params *p) {
    unsigned i;
    memset(p, 0, sizeof(*p));
    for (i = 0; i < sizeof(p->masks) / sizeof(p->masks[0]); i++) {
        unsigned j;
        for (j = 0; j < sizeof(p->masks[i].bits) / sizeof(p->masks[i].bits[0]); j++) p->masks[i].bits[j] = UINT_MAX;
    }
    for (i = 0; i < sizeof(p->intervals) / sizeof(p->intervals[0]); i++) {
        p->intervals[i].min = 0; p->intervals[i].max = UINT_MAX;
    }
    p->rmask = UINT_MAX;
}
static void mask_set(struct snd_pcm_hw_params *p, unsigned param, unsigned value) {
    struct snd_mask *m = &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK];
    memset(m, 0, sizeof(*m)); m->bits[value / 32] = 1U << (value % 32);
}
static void interval_set(struct snd_pcm_hw_params *p, unsigned param, unsigned value) {
    struct snd_interval *v = &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    memset(v, 0, sizeof(*v)); v->min = v->max = value; v->integer = 1;
}
static void format_params(struct snd_pcm_hw_params *p, unsigned rate, unsigned channels, unsigned format) {
    params_any(p);
    mask_set(p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    mask_set(p, SNDRV_PCM_HW_PARAM_FORMAT, format);
    mask_set(p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    interval_set(p, SNDRV_PCM_HW_PARAM_RATE, rate);
    interval_set(p, SNDRV_PCM_HW_PARAM_CHANNELS, channels);
}
static int rejected(int fd, unsigned rate, unsigned channels, unsigned format) {
    struct snd_pcm_hw_params p;
    format_params(&p, rate, channels, format);
    errno = 0;
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p) < 0 && errno == EINVAL) return 0;
    errno = EPROTO; return -1;
}
static int setup_pcm(int fd) {
    struct snd_pcm_hw_params p;
    struct snd_pcm_sw_params s;
    snd_pcm_uframes_t boundary = BUFFER;
    format_params(&p, RATE, 1, SNDRV_PCM_FORMAT_S16_LE);
    interval_set(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
    interval_set(&p, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
    interval_set(&p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, BUFFER);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) return -1;
    {
        const unsigned names[] = {SNDRV_PCM_HW_PARAM_RATE, SNDRV_PCM_HW_PARAM_CHANNELS,
            SNDRV_PCM_HW_PARAM_PERIOD_SIZE, SNDRV_PCM_HW_PARAM_PERIODS, SNDRV_PCM_HW_PARAM_BUFFER_SIZE};
        const unsigned values[] = {RATE, 1, PERIOD, PERIODS, BUFFER};
        unsigned i;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            const struct snd_interval *v = &p.intervals[names[i] - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
            if (v->min != values[i] || v->max != values[i] || v->empty) { errno = EPROTO; return -1; }
        }
    }
    while (boundary <= (snd_pcm_uframes_t)LONG_MAX / 2 - BUFFER) boundary *= 2;
    memset(&s, 0, sizeof(s));
    s.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    s.period_step = 1; s.avail_min = PERIOD; s.xfer_align = 1;
    s.start_threshold = boundary; /* Both streams explicitly START, never auto-start. */
    s.stop_threshold = BUFFER; s.boundary = boundary;
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &s) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) return -1;
    return 0;
}
static long transfer(struct run *r, int fd, int capture, void *data, size_t frames) {
    struct snd_xferi x;
    int rc, error;
    memset(&x, 0, sizeof(x)); x.buf = data; x.frames = frames;
    rc = ioctl(fd, capture ? SNDRV_PCM_IOCTL_READI_FRAMES : SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x);
    if (rc < 0 || x.result < 0) {
        error = rc < 0 ? errno : (int)-x.result;
        if (error == EAGAIN) { if (capture) r->read_eagain++; else r->write_eagain++; return 0; }
        if (error == EINTR) return 0;
        if (error == EPIPE || error == ESTRPIPE) r->xruns++;
        r->ioctl_errors++; errno = error; fail(r, capture ? "ALSA READI_FRAMES" : "ALSA WRITEI_FRAMES"); return -1;
    }
    if (x.result <= 0 || (snd_pcm_uframes_t)x.result > frames) { errno = EIO; fail(r, "invalid ALSA transfer result"); return -1; }
    if ((size_t)x.result < frames) { if (capture) r->short_reads++; else r->short_writes++; }
    return (long)x.result;
}
static int save(int dir, const char *name, const void *data, size_t bytes) {
    const uint8_t *p = data; size_t done = 0;
    int fd = openat(dir, name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    while (done < bytes) {
        ssize_t n = write(fd, p + done, bytes - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        done += (size_t)n;
    }
    return close(fd);
}
static void js(FILE *f, const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    fputc('"', f);
    for (; *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
        else if (*p < 32) fprintf(f, "\\u%04x", (unsigned)*p); else fputc(*p, f);
    }
    fputc('"', f);
}
static void json_controls(FILE *f, const struct controls *c) {
    fprintf(f, "{\"state\":%d,\"tone\":%d,\"ring\":%d,\"loopback\":%d,\"auto_mode\":%d}",
        c->state, c->tone, c->ring, c->loop, c->automatic);
}
int main(int argc, char **argv) {
    struct run r = {.control=-1, .playback=-1, .capture=-1, .lock=-1, .dir=-1};
    struct sigaction sa; struct controls configured;
    uint8_t *tx = NULL, *rx = NULL, zeros[PERIOD * 2] = {0};
    uint32_t random = SEED; uint16_t endian = 1;
    int hook = -1, rc = 1; long duration = 3; char *end, chip[160];
    int64_t deadline = 0, next_hook = 0;
    size_t i;
    if (argc != 2 && argc != 4) goto usage;
    if (argc == 4) {
        if (strcmp(argv[2], "--seconds")) goto usage;
        errno = 0; duration = strtol(argv[3], &end, 10);
        if (errno || !*argv[3] || *end || duration < 1 || duration > 600) goto usage;
    }
    if (*(uint8_t *)&endian != 1) goto usage;
    r.seconds = (unsigned)duration; r.target = (size_t)duration * RATE; r.rx_target = r.target + RATE * 2;
    if (mkdir(argv[1], 0700)) { perror("new evidence directory"); return 1; }
    r.dir = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (r.dir < 0) { perror("open evidence directory"); return 1; }
    memset(&sa, 0, sizeof(sa)); sa.sa_handler = signal_stop; sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL) || sigaction(SIGHUP, &sa, NULL)) { fail(&r, "signal handlers"); goto done; }
    tx = malloc(r.target * 2); rx = malloc(r.rx_target * 2);
    if (!tx || !rx) { fail(&r, "allocate evidence buffers"); goto done; }
    for (i = 0; i < r.target; i++) {
        uint16_t v; random ^= random << 13; random ^= random >> 17; random ^= random << 5;
        v = (uint16_t)(int16_t)((int)(random % 8191U) - 4095);
        tx[2*i] = (uint8_t)v; tx[2*i+1] = (uint8_t)(v >> 8);
    }
    r.lock = open("/tmp/fxs-alsa-test.lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (r.lock < 0 || flock(r.lock, LOCK_EX | LOCK_NB)) { fail(&r, "exclusive ALSA test lock"); goto done; }
    if (attr("chip", chip, sizeof(chip)) || strcmp(chip, "Le9641 (RCN=0x08 PCN=0x49 ch=1 ZSI)")) { errno = ENODEV; fail(&r, "require identified Le9641"); goto done; }
    if (snapshot(&r.original)) { fail(&r, "snapshot original controls"); goto done; }
    r.snapshot_ok = 1;
    if (r.original.state >= 2 || r.original.tone || r.original.ring || r.original.loop) { errno = EBUSY; fail(&r, "require idle FXS controls"); goto done; }
    r.control = open("/dev/fxs0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (r.control < 0 || flock(r.control, LOCK_EX | LOCK_NB)) { fail(&r, "open/lock control only FXS descriptor"); goto done; }
    if (ioctl(r.control, HOOK, &hook) < 0 || hook) { if (hook) errno = EBUSY; fail(&r, "require on-hook line"); goto done; }
    r.playback = open(PLAY, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    r.capture = open(REC, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (r.playback < 0 || r.capture < 0) { fail(&r, "open exclusive ALSA playback/capture"); goto done; }
    {
        int fds[2] = {r.playback, r.capture}; unsigned j;
        for (j = 0; j < 2; j++) {
            struct snd_pcm_info info;
            memset(&info, 0, sizeof(info));
            if (ioctl(fds[j], SNDRV_PCM_IOCTL_INFO, &info) < 0 || info.card != 0 || info.device != 0 ||
                info.stream != (j == 0 ? SNDRV_PCM_STREAM_PLAYBACK : SNDRV_PCM_STREAM_CAPTURE) ||
                strncmp((const char *)info.id, "FXS PCM", sizeof(info.id))) {
                errno = ENODEV; fail(&r, "ALSA PCM identity mismatch"); goto done;
            }
            if (rejected(fds[j], 16000, 1, SNDRV_PCM_FORMAT_S16_LE) ||
                rejected(fds[j], RATE, 2, SNDRV_PCM_FORMAT_S16_LE) ||
                rejected(fds[j], RATE, 1, SNDRV_PCM_FORMAT_U8)) { fail(&r, "unsupported ALSA format unexpectedly accepted"); goto done; }
            r.negative_checks += 3;
        }
    }
    if (setup_pcm(r.playback) || setup_pcm(r.capture)) { fail(&r, "ALSA hardware/software parameters"); goto done; }
    if (stop_signal) { errno = EINTR; fail(&r, "signal before controls changed"); goto done; }
    r.changed = 1;
    if (automatic(0)) { fail(&r, "disable automatic control"); goto done; }
    if (ctl(&r, RING, 0, 0) || ctl(&r, TONE, 0, 0) || ctl(&r, LOOP, 1, 0)) goto done;
    if (snapshot(&configured) || configured.state != 2 || configured.tone || configured.ring || !configured.loop || configured.automatic) { errno = EIO; fail(&r, "confirm loopback controls"); goto done; }
    if (attr("stats", r.before, sizeof(r.before))) { fail(&r, "before stats"); goto done; }
    /* Prefill 320 ms before START; capture begins first. No FXS read/write. */
    while (r.tx_frames < BUFFER && !r.error && !stop_signal) {
        size_t want = BUFFER - r.tx_frames;
        long n;
        if (want > PERIOD) want = PERIOD;
        n = transfer(&r, r.playback, 0, tx + r.tx_frames * 2, want);
        if (n <= 0) { if (!r.error) { errno = EIO; fail(&r, "ALSA playback prefill stalled"); } break; }
        r.tx_frames += (size_t)n;
    }
    if (r.error || stop_signal) goto done;
    r.started = ms(); deadline = r.started + ((int64_t)duration + 8) * 1000; next_hook = r.started;
    if (r.started < 0 || ioctl(r.capture, SNDRV_PCM_IOCTL_START) < 0 || ioctl(r.playback, SNDRV_PCM_IOCTL_START) < 0) { fail(&r, "start raw ALSA streams"); goto done; }
    while (!r.error && !stop_signal) {
        struct pollfd p[2] = {{r.capture, POLLIN, 0}, {r.playback, POLLOUT, 0}};
        int64_t tick = ms(); int ready;
        if (tick < 0 || tick >= deadline) { errno = ETIMEDOUT; fail(&r, "ALSA stream deadline"); break; }
        if (r.rx_frames >= r.rx_target && r.tx_frames == r.target) { r.complete = 1; break; }
        if (tick >= next_hook) {
            if (ioctl(r.control, HOOK, &hook) < 0 || hook) { if (hook) errno = EBUSY; fail(&r, "streaming hook check"); break; }
            next_hook = tick + 100;
        }
        ready = poll(p, 2, 20); r.polls++;
        if (ready < 0) { if (errno == EINTR) continue; fail(&r, "ALSA poll"); break; }
        if ((p[0].revents | p[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
            struct snd_pcm_status status; int k;
            for (k = 0; k < 2; k++) {
                memset(&status, 0, sizeof(status));
                if (!ioctl(p[k].fd, SNDRV_PCM_IOCTL_STATUS, &status) && status.state == SNDRV_PCM_STATE_XRUN) r.xruns++;
            }
            errno = EIO; fail(&r, "ALSA poll error (status xrun counted)"); break;
        }
        if ((p[0].revents & POLLIN) && r.rx_frames < r.rx_target) {
            size_t want = r.rx_target - r.rx_frames; long n;
            if (want > PERIOD) want = PERIOD;
            n = transfer(&r, r.capture, 1, rx + r.rx_frames * 2, want);
            if (n > 0) r.rx_frames += (size_t)n;
        }
        if ((p[1].revents & POLLOUT) && !r.error) {
            size_t want = r.target - r.tx_frames; long n; int silence = want == 0;
            if (!want || want > PERIOD) want = PERIOD;
            n = transfer(&r, r.playback, 0, silence ? zeros : tx + r.tx_frames * 2, want);
            if (n > 0) { if (silence) r.silence_frames += (size_t)n; else r.tx_frames += (size_t)n; }
        }
    }
done:
    if (stop_signal) { errno = EINTR; fail(&r, "signal requested stop"); }
    r.ended = ms();
    /* DROP both ALSA streams before restoring analog controls, also on setup errors. */
    if (r.playback >= 0) { if (ioctl(r.playback, SNDRV_PCM_IOCTL_DROP) < 0 && errno != EBADFD) { r.ioctl_errors++; fail(&r, "drop playback"); } close(r.playback); }
    if (r.capture >= 0) { if (ioctl(r.capture, SNDRV_PCM_IOCTL_DROP) < 0 && errno != EBADFD) { r.ioctl_errors++; fail(&r, "drop capture"); } close(r.capture); }
    if (r.changed && r.snapshot_ok) {
        ctl(&r, TONE, 0, 1); ctl(&r, RING, 0, 1);
        ctl(&r, LOOP, r.original.loop, 1); ctl(&r, STATE, r.original.state, 1);
        ctl(&r, TONE, r.original.tone, 1);
        if (automatic(r.original.automatic)) r.restore_errors++;
        if (snapshot(&r.final) || !equal(&r.original, &r.final)) r.restore_errors++;
        r.restored = !r.restore_errors;
    }
    if (r.snapshot_ok && attr("stats", r.after, sizeof(r.after))) fail(&r, "after stats");
    if (r.control >= 0) close(r.control);
    if (r.lock >= 0) close(r.lock);
    if (save(r.dir, "tx.s16le", tx, r.tx_frames * 2) || save(r.dir, "rx.s16le", rx, r.rx_frames * 2) ||
        save(r.dir, "stats-before.txt", r.before, strlen(r.before)) || save(r.dir, "stats-after.txt", r.after, strlen(r.after))) fail(&r, "save raw evidence");
    r.complete = r.complete && !r.error && !r.xruns && r.restored && r.tx_frames == r.target && r.rx_frames == r.rx_target;
    {
        int fd = openat(r.dir, "summary.json", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
        if (!f) { if (fd >= 0) close(fd); perror("summary"); }
        else {
            fprintf(f, "{\n\"schema\":1,\"tool\":\"fxs-alsa-test\",\"transport\":\"raw ALSA RW_INTERLEAVED ioctl READI/WRITEI\",\n");
            fprintf(f, "\"playback_device\":\"%s\",\"capture_device\":\"%s\",\"fxs_pcm_read_write_calls\":0,\n", PLAY, REC);
            fprintf(f, "\"status\":\"%s\",\"capture_complete\":%s,\"sample_rate\":8000,\"format\":\"S16_LE mono\",\n", r.complete ? "CAPTURED_REQUIRES_VERIFICATION" : "CAPTURE_FAILED", r.complete ? "true" : "false");
            fprintf(f, "\"period_frames\":160,\"periods\":16,\"buffer_frames\":2560,\"negative_format_checks_passed\":%d,\n", r.negative_checks);
            fprintf(f, "\"sequence\":\"xorshift32-mod8191-minus4095-v1\",\"seed\":%" PRIu32 ",\n", SEED);
            fprintf(f, "\"requested_samples\":%zu,\"tx_samples\":%zu,\"rx_samples\":%zu,\"requested_rx_samples\":%zu,\"silence_padding_frames\":%zu,\n", r.target, r.tx_frames, r.rx_frames, r.rx_target, r.silence_frames);
            fprintf(f, "\"requested_seconds\":%u,\"stream_elapsed_ms\":%" PRId64 ",\"signal\":%d,\"capture_error\":%d,\"errno\":%d,\"xruns\":%d,\n", r.seconds, r.started > 0 && r.ended > r.started ? r.ended-r.started : 0, (int)stop_signal, r.error, r.error_number, r.xruns);
            fprintf(f, "\"ioctl_errors\":%d,\"restore_errors\":%d,\"restored\":%s,\"short_reads\":%u,\"short_writes\":%u,\"read_eagain\":%u,\"write_eagain\":%u,\"poll_calls\":%u,\n", r.ioctl_errors, r.restore_errors, r.restored ? "true" : "false", r.short_reads, r.short_writes, r.read_eagain, r.write_eagain, r.polls);
            fputs("\"error\":", f); js(f, r.reason);
            fputs(",\n\"original_controls\":", f); if (r.snapshot_ok) json_controls(f, &r.original); else fputs("null", f);
            fputs(",\n\"final_controls\":", f); if (r.restored) json_controls(f, &r.final); else fputs("null", f);
            fputs(",\n\"stats_before\":", f); js(f, r.before); fputs(",\n\"stats_after\":", f); js(f, r.after);
            fputs(",\n\"boundaries\":[\"Independent full-sample verifier required; no PCM PASS asserted\",\"TX records accepted ALSA frames, not measured physical transmission\",\"Silence padding keeps playback running during RX tail; padding excluded from tx.s16le\",\"Advisory locks do not exclude uncooperative FXS users\",\"Deadlines do not bound stuck kernel calls\",\"No analog or operator service validation\",\"Cannot restore after SIGKILL or power loss\"]\n}\n", f);
            if (ferror(f)) r.error = 1;
            if (fclose(f)) r.error = 1;
            if (r.complete && !r.error) rc = 0;
        }
    }
    free(tx); free(rx); if (close(r.dir)) rc = 1;
    fprintf(stderr, "%s: %s errno=%d; offline full-sample verification required\n", rc ? "capture failed" : "capture saved", r.reason, r.error_number);
    return rc;
usage:
    fprintf(stderr, "Usage: %s NEW_OUTPUT_DIRECTORY [--seconds 1..600]\n", argv[0]); return 2;
}
