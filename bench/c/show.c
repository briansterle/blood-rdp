/* show: puts the scene on $DISPLAY. It shows the still desktop until SIGUSR1,
 * then runs the workload. Prints "frame <n> <before_ns> <drawn_ns>" per frame. */
#include "scene.h"
#include "util.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <signal.h>
#include <sys/ipc.h>
#include <sys/shm.h>

int main(int argc, char **argv) {
    int w = num(argc, argv, "width", "1280"), h = num(argc, argv, "height", "720");
    int workload = scene_workload(opt(argc, argv, "workload", "idle"));
    double fps = num(argc, argv, "fps", "60");
    int freeze_at = num(argc, argv, "freeze-at", "0"); /* for the self-check: hold this frame ... */
    double freeze_s = num(argc, argv, "freeze-ms", "0") / 1000; /* ... for this long */
    if (workload < 0) { fprintf(stderr, "unknown workload\n"); return 2; }
    sigset_t go; sigemptyset(&go); sigaddset(&go, SIGUSR1); sigprocmask(SIG_BLOCK, &go, NULL);
    setvbuf(stdout, NULL, _IOLBF, 0);
    precise_timers();
    Scene *s = scene_new(w, h, workload, strtoull(opt(argc, argv, "seed", "1"), NULL, 10));

    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "no display\n"); return 2; }
    XSetWindowAttributes a = {.override_redirect = True};
    Window win = XCreateWindow(d, DefaultRootWindow(d), 0, 0, w, h, 0, CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect, &a);
    XShmSegmentInfo shm;
    XImage *img = XShmCreateImage(d, DefaultVisual(d, 0), DefaultDepth(d, 0), ZPixmap, NULL, &shm, w, h);
    shm.shmid = shmget(IPC_PRIVATE, (size_t)img->bytes_per_line * h, IPC_CREAT | 0600);
    shm.shmaddr = img->data = shmat(shm.shmid, 0, 0);
    shm.readOnly = False;
    XShmAttach(d, &shm); XSync(d, False);
    shmctl(shm.shmid, IPC_RMID, 0);
    XMapWindow(d, win);
    GC gc = XCreateGC(d, win, 0, NULL);
    scene_render(s, 0, (uint32_t *)img->data);
    XShmPutImage(d, win, gc, img, 0, 0, 0, 0, w, h, False);
    XSync(d, False);
    printf("ready\n");

    int sig; sigwait(&go, &sig);
    int64_t start = now_ns();
    int last = 0, produced = 0;
    for (;;) {
        /* The newest frame that is due. A late frame is skipped, not queued. */
        double t = (now_ns() - start) / 1e9;
        int n = last;
        while (scene_due(s, n + 1, fps) <= t) n++;
        if (n > last) {
            Rect r[64];
            scene_render(s, n, (uint32_t *)img->data);
            int k = scene_damage(s, last, n, r);
            int64_t before = now_ns();
            for (int i = 0; i < k; i++) XShmPutImage(d, win, gc, img, r[i].x, r[i].y, r[i].x, r[i].y, r[i].w, r[i].h, False);
            XSync(d, False);
            printf("frame %d %ld %ld\n", n, before, now_ns());
            last = n;
            if (++produced == freeze_at) sleep_until(now_ns() + (int64_t)(freeze_s * 1e9));
        }
        if (scene_due(s, last + 1, fps) > 1e8) { sigwait(&go, &sig); continue; }
        sleep_until(start + (int64_t)(scene_due(s, last + 1, fps) * 1e9));
    }
}
