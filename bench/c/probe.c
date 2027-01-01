/* probe: a small window whose 48x48 box is #FFD040 while a button or key is
 * down and white otherwise. Prints "input <down> <received_ns> <drawn_ns>". */
#include "scene.h"
#include "util.h"
#include <X11/Xlib.h>

int main(int argc, char **argv) {
    int w = num(argc, argv, "width", "1280"), h = num(argc, argv, "height", "720");
    int64_t delay = (int64_t)(num(argc, argv, "delay-ms", "0") * 1e6); /* self-check: answer this much later */
    int dead = num(argc, argv, "dead", "0");                            /* self-check: never answer */
    setvbuf(stdout, NULL, _IOLBF, 0);
    precise_timers();
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "no display\n"); return 2; }
    Rect r = probe_window(w, h), b = probe_box(w, h);
    XSetWindowAttributes a = {.override_redirect = True, .background_pixel = 0x707880,
        .event_mask = ButtonPressMask | ButtonReleaseMask | KeyPressMask | KeyReleaseMask | ExposureMask};
    Window win = XCreateWindow(d, DefaultRootWindow(d), r.x, r.y, r.w, r.h, 0, CopyFromParent, InputOutput, CopyFromParent,
                               CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
    GC gc = XCreateGC(d, win, 0, NULL);
    XAutoRepeatOff(d);
    XMapRaised(d, win);
    int down = 0, ready = 0;
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        int64_t got = now_ns();
        int input = e.type == ButtonPress || e.type == KeyPress || e.type == ButtonRelease || e.type == KeyRelease;
        if (input) {
            down = e.type == ButtonPress || e.type == KeyPress;
            if (dead) continue;
            if (delay) sleep_until(got + delay);
        } else if (e.type != Expose) continue;
        XSetForeground(d, gc, down ? 0xFFD040 : 0xFFFFFF);
        XFillRectangle(d, win, gc, b.x - r.x, b.y - r.y, b.w, b.h);
        XSync(d, False);
        if (input) printf("input %d %ld %ld\n", down, got, now_ns());
        else if (!ready++) printf("ready\n");
    }
}
