/* watch: looks at an Xvfb framebuffer through shared memory (Xvfb -fbdir), so
 * looking costs the X server nothing. Every time is CLOCK_MONOTONIC in ns.
 *   watch connect  first SYN to a port, until the whole first picture is there
 *   watch frames   which scene frames appear, and how faithful they are
 *   watch latency  XTEST input, until the probe's box changes colour
 *   watch park     moves the pointer out of the compared picture
 * Output: one JSON object per line. */
#include "scene.h"
#include "util.h"
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <math.h>
#include <net/ethernet.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int W, H, stride;
static const uint32_t *fb;
static int64_t last_poll, worst_gap; /* the longest time nobody looked = the detection resolution */

static void open_fb(const char *path) { /* an XWD file: a big-endian header, colours, pixels */
    struct stat st;
    int f = open(path, O_RDONLY);
    if (f < 0 || fstat(f, &st)) { perror(path); exit(2); }
    const uint32_t *x = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, f, 0);
    if (x == MAP_FAILED) { perror("mmap"); exit(2); }
    int bpp = ntohl(x[11]);
    stride = ntohl(x[12]) / 4;
    if ((int)ntohl(x[4]) < W || (int)ntohl(x[5]) < H || bpp != 32) { fprintf(stderr, "unexpected framebuffer format\n"); exit(2); }
    fb = (const uint32_t *)((const char *)x + ntohl(x[0]) + ntohl(x[19]) * 12);
}
static void polled(int64_t t) { if (last_poll && t - last_poll > worst_gap) worst_gap = t - last_poll; last_poll = t; }
static void restart_gap(void) { last_poll = worst_gap = 0; }
static int overlaps(Rect a, int x, int y, int w, int h) { return x < a.x + a.w && a.x < x + w && y < a.y + a.h && a.y < y + h; }

/* ---- connect ---- */
enum { TILE = 16 };
static int tile_here(const uint32_t *want, int tx, int ty) {
    int diff = 0;
    for (int y = 2; y < TILE; y += 4) for (int x = 2; x < TILE; x += 4) {
        uint32_t p = fb[(ty + y) * stride + tx + x], q = want[(ty + y) * W + tx + x];
        for (int k = 0; k < 24; k += 8) diff += abs((int)(p >> k & 255) - (int)(q >> k & 255));
    }
    return diff < 48 * 32; /* a mean error below 32 of 255: lossy is fine, wrong or missing is not */
}
static int cmd_connect(int argc, char **argv) {
    int port = num(argc, argv, "port", NULL);
    int64_t timeout = (int64_t)(num(argc, argv, "timeout-ms", "20000") * 1e6);
    uint32_t *want = malloc((size_t)W * H * 4);
    scene_render(scene_new(W, H, IDLE, strtoull(opt(argc, argv, "seed", "1"), NULL, 10)), 0, want);
    int s = socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK, htons(ETH_P_ALL));
    if (s < 0) { perror("packet socket (needs root)"); return 2; }
    int on = 1; setsockopt(s, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof on);
    printf("{\"ready\": true}\n");
    Rect probe = probe_window(W, H);
    int64_t syn = 0, first = 0, whole = 0, start = now_ns(), t;
    int here = 0, all = 0, miss_x = -1, miss_y = -1;
    while (!whole && (t = now_ns()) - start < timeout) {
        while (!syn) {
            char buf[2048], ctl[256]; struct iovec io = {buf, sizeof buf};
            struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl};
            ssize_t n = recvmsg(s, &m, 0);
            if (n < 0) break;
            struct iphdr *ip = (void *)buf;
            if (n < 40 || ip->version != 4 || ip->protocol != IPPROTO_TCP) continue;
            struct tcphdr *tcp = (void *)(buf + ip->ihl * 4);
            if (!tcp->syn || tcp->ack || ntohs(tcp->dest) != port) continue;
            struct timespec real, *ts = NULL; clock_gettime(CLOCK_REALTIME, &real);
            int64_t mono = now_ns();
            for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) if (c->cmsg_type == SCM_TIMESTAMPNS) ts = (void *)CMSG_DATA(c);
            syn = ts ? mono - ((real.tv_sec - ts->tv_sec) * 1000000000ll + real.tv_nsec - ts->tv_nsec) : mono;
        }
        here = all = 0; miss_x = miss_y = -1;
        for (int y = 0; y + TILE <= H; y += TILE) for (int x = 0; x + TILE <= W; x += TILE) {
            if (overlaps(probe, x, y, TILE, TILE)) continue;
            int ok = tile_here(want, x, y);
            all++; here += ok;
            if (!ok) { miss_x = x; miss_y = y; }
        }
        int64_t done = now_ns();
        polled(t);
        if (!first && here * 20 >= all) first = done;
        if (here == all) whole = done;
        usleep(500);
    }
    printf("{\"syn\": %ld, \"first\": %ld, \"complete\": %ld, \"tiles_here\": %d, \"tiles\": %d, \"a_missing_tile\": [%d, %d], \"resolution_us\": %ld}\n",
           syn, first, whole, here, all, miss_x, miss_y, worst_gap / 1000);
    return 0;
}

/* ---- frames ---- */
static double psnr(const Scene *s, int n, const uint32_t *shot, uint32_t *tmp) {
    Rect probe = probe_window(W, H);
    double sum = 0; long count = 0;
    scene_render(s, n, tmp);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        if (overlaps(probe, x, y, 1, 1)) continue;
        uint32_t p = shot[y * W + x], q = tmp[y * W + x];
        for (int k = 0; k < 24; k += 8) { int e = (int)(p >> k & 255) - (int)(q >> k & 255); sum += e * e; }
        count += 3;
    }
    return sum == 0 ? 99 : 10 * log10(255.0 * 255.0 * count / sum); /* 99 stands for exact */
}
static int cmd_frames(int argc, char **argv) {
    enum { SHOTS = 5, MAXF = 1 << 16 };
    int workload = scene_workload(opt(argc, argv, "workload", NULL));
    Scene *s = scene_new(W, H, workload, strtoull(opt(argc, argv, "seed", "1"), NULL, 10));
    int64_t length = (int64_t)(num(argc, argv, "seconds", "5") * 1e9);
    static int ns[MAXF]; static int64_t ts[MAXF];
    uint32_t *shot[SHOTS]; int shot_n[SHOTS], shots = 0, count = 0, last = num(argc, argv, "from", "0"), part = last, partial = 0;
    for (int i = 0; i < SHOTS; i++) { shot[i] = malloc((size_t)W * H * 4); memset(shot[i], 1, (size_t)W * H * 4); }
    for (int n = last + 1200; n > last; n--) if (scene_shows(s, n, fb, stride) == 2) last = part = n; /* what is there already is not news */
    printf("{\"ready\": true}\n");
    int64_t start = now_ns(), t;
    while ((t = now_ns()) - start < length) {
        polled(t);
        int seen = 0;
        for (int n = last + 1; n <= last + 1200 && !seen; n++) {
            int state = scene_shows(s, n, fb, stride);
            if (state == 2) seen = n;
            if (state && n > part) { part = n; partial++; } /* a part of a newer frame: progress, but a torn picture */
        }
        if (seen && count < MAXF) { last = seen; ns[count] = seen; ts[count++] = now_ns(); }
        /* Copy a few frames to compare later. Keep a copy only if the frame was still there afterwards. */
        if (shots < SHOTS && t - start > length * (2 * shots + 1) / (2 * SHOTS) && (seen || workload == IDLE)) {
            sleep_until(now_ns() + 2000000); /* some clients paint a frame piece by piece, for less than 1 ms */
            for (int y = 0; y < H; y++) memcpy(shot[shots] + y * W, fb + y * stride, W * 4);
            if (workload == IDLE || scene_shows(s, seen, fb, stride) == 2) shot_n[shots++] = workload == IDLE ? 0 : seen;
        }
        sleep_until(now_ns() + 100000);
    }
    int64_t end = now_ns();
    printf("{\"start\": %ld, \"end\": %ld, \"resolution_us\": %ld, \"partial\": %d, \"frames\": [", start, end, worst_gap / 1000, partial);
    for (int i = 0; i < count; i++) printf("%s[%d, %ld]", i ? ", " : "", ns[i], ts[i]);
    printf("], \"psnr\": [");
    uint32_t *tmp = malloc((size_t)W * H * 4);
    for (int i = 0; i < shots; i++) printf("%s[%d, %.2f]", i ? ", " : "", shot_n[i], psnr(s, shot_n[i], shot[i], tmp));
    printf("]}\n");
    return 0;
}

/* ---- latency ---- */
static int sample_box(int x, int y, int down) { /* how many of 16 points in the box have the wanted colour */
    int n = 0;
    for (int j = 22; j < 46; j += 7) for (int i = 22; i < 46; i += 7) { /* the lower right part, clear of the pointer */
        uint32_t p = fb[(y + j) * stride + x + i];
        int r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
        n += r > 180 && g > 140 && (down ? b < 140 : b > 180);
    }
    return n;
}
static int wait_box(int x, int y, int down, int64_t until, int64_t *first) {
    for (int64_t t; (t = now_ns()) < until;) {
        int n = sample_box(x, y, down);
        polled(t);
        if (n && first && !*first) *first = now_ns();
        if (n == 16) return 1;
        sleep_until(now_ns() + 20000);
    }
    return 0;
}
static int cmd_latency(int argc, char **argv) {
    Display *d = XOpenDisplay(opt(argc, argv, "display", NULL));
    if (!d) { fprintf(stderr, "no display\n"); return 2; }
    int trials = num(argc, argv, "trials", "30"), warmup = num(argc, argv, "warmup", "4");
    int px = num(argc, argv, "pointer-x", NULL), py = num(argc, argv, "pointer-y", NULL);
    int bx = num(argc, argv, "box-x", NULL), by = num(argc, argv, "box-y", NULL);
    double lo = num(argc, argv, "min-gap-ms", "150"), hi = num(argc, argv, "max-gap-ms", "450");
    int64_t timeout = (int64_t)(num(argc, argv, "timeout-ms", "3000") * 1e6);
    int key = !strcmp(opt(argc, argv, "input", "button"), "key") ? XKeysymToKeycode(d, XK_F7) : 0;
    uint64_t rng = strtoull(opt(argc, argv, "seed", "1"), NULL, 10);
    /* Approach in steps, like a hand does. xfreerdp on Xvfb reports each motion one step late, so after
     * a single jump its server would still have the old position. */
    for (int i = 4; i >= 0; i--) { XTestFakeMotionEvent(d, 0, px - 2 * i, py - i, 0); XFlush(d); sleep_until(now_ns() + 60000000); }
    int down = 0;
    for (int i = -warmup; i < trials; i++) {
        down = !down;
        double gap = lo + (hi - lo) * (double)(rng_next(&rng) >> 11) / 9007199254740992.0;
        sleep_until(now_ns() + (int64_t)(gap * 1e6));
        /* The box must show the other state now, or the change we wait for means nothing. */
        int valid = sample_box(bx, by, !down) == 16;
        restart_gap();
        int64_t t0 = now_ns(), first = 0;
        if (key) XTestFakeKeyEvent(d, key, down, 0); else XTestFakeButtonEvent(d, 1, down, 0);
        XFlush(d);
        int ok = wait_box(bx, by, down, t0 + timeout, &first);
        int64_t t1 = now_ns();
        printf("{\"trial\": %d, \"down\": %d, \"valid\": %s, \"seen\": %s, \"inject\": %ld, \"first\": %ld, \"all\": %ld, \"resolution_us\": %ld}\n",
               i, down, valid ? "true" : "false", ok ? "true" : "false", t0, first, t1, worst_gap / 1000);
        if (!ok && !wait_box(bx, by, down, t1 + 5000000000ll, NULL)) { /* late is fine for the next trial, never is not */
            printf("{\"gave_up\": \"the box did not change within %d s\", \"trials_left\": %d}\n", (int)(timeout / 1000000000) + 5, trials - i - 1);
            break;
        }
    }
    if (down) { if (key) XTestFakeKeyEvent(d, key, 0, 0); else XTestFakeButtonEvent(d, 1, 0, 0); XSync(d, False); }
    return 0;
}

/* ---- park ---- */
static int cmd_park(int argc, char **argv) { /* X draws the pointer into the picture: put it where nobody compares */
    Display *d = XOpenDisplay(opt(argc, argv, "display", NULL));
    if (!d) { fprintf(stderr, "no display\n"); return 2; }
    XTestFakeMotionEvent(d, 0, num(argc, argv, "pointer-x", NULL), num(argc, argv, "pointer-y", NULL), 0);
    XSync(d, False);
    return 0;
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";
    setvbuf(stdout, NULL, _IOLBF, 0);
    precise_timers();
    if (argc < 2) { fprintf(stderr, "usage: watch connect|frames|latency|park --fb FILE ...\n"); return 2; }
    W = num(argc, argv, "width", "1280"); H = num(argc, argv, "height", "720");
    if (!strcmp(cmd, "park")) return cmd_park(argc, argv);
    open_fb(opt(argc, argv, "fb", NULL));
    if (!strcmp(cmd, "connect")) return cmd_connect(argc, argv);
    if (!strcmp(cmd, "frames")) return cmd_frames(argc, argv);
    if (!strcmp(cmd, "latency")) return cmd_latency(argc, argv);
    fprintf(stderr, "unknown command\n");
    return 2;
}
