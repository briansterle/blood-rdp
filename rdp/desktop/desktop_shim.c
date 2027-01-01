/* What a desktop needs from Linux and from X that Blood's library does not have. Nothing here waits for
 * long or keeps anything between calls. */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

#include <xcb/randr.h>
#include <xcb/xcb.h>

/* Makes this process the parent of every orphan below it. A desktop has many: whatever starts in the
 * background leaves its parent behind, and would outlive the desktop unseen. */
int32_t rk_adopt(void) {
    prctl(PR_SET_NAME, "blood-rdp-keep"); /* it was started as /proc/self/exe */
    return prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
}

/* A descriptor that becomes readable when a child ends or this process is told to stop, or -1. Children
 * started after this would be deaf to the same signals. */
int32_t rk_watch(void) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &set, NULL) != 0) return -1;
    return signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
}

/* Empties the descriptor and returns whether one of its signals was to stop. */
int32_t rk_told_to_stop(int32_t fd) {
    struct signalfd_siginfo one;
    int32_t stop = 0;
    while (read(fd, &one, sizeof one) == (ssize_t)sizeof one) stop |= one.ssi_signo != SIGCHLD;
    return stop;
}

/* Takes leave of one child that has ended and returns its id. 0: all others run. -1: there are none. */
int64_t rk_reap(void) { return waitpid(-1, NULL, WNOHANG); }

/* Signals a process, and with it the group it leads, if it leads one. */
void rk_signal(uint32_t pid, int32_t number) {
    if (pid < 2 || pid > INT32_MAX) return;
    if (kill(-(pid_t)pid, number) != 0) kill((pid_t)pid, number);
}

/* Millimeters at 96 dots per inch, which is what programs take for normal. */
static uint32_t millimeters(uint32_t pixels) { return (pixels * 254 + 480) / 960; }

static void set_screen(xcb_connection_t *x, xcb_window_t root, uint32_t width, uint32_t height) {
    xcb_randr_set_screen_size(x, root, (uint16_t)width, (uint16_t)height, millimeters(width), millimeters(height));
}

/* The mode of this size, which is made if there is none yet. 0 if that fails. */
static xcb_randr_mode_t mode_of(xcb_connection_t *x, xcb_window_t root, const xcb_randr_get_screen_resources_current_reply_t *have,
                                xcb_randr_output_t output, uint32_t width, uint32_t height) {
    xcb_randr_mode_info_iterator_t each = xcb_randr_get_screen_resources_current_modes_iterator(have);
    for (; each.rem; xcb_randr_mode_info_next(&each)) {
        if (each.data->width == width && each.data->height == height) return each.data->id;
    }
    char name[32];
    int length = snprintf(name, sizeof name, "%ux%u", width, height);
    /* The display has no timing. Programs compute a rate from this, and 60 Hz is a good one to find. */
    xcb_randr_mode_info_t info = {.width = (uint16_t)width, .height = (uint16_t)height, .dot_clock = width * height * 60,
                                  .hsync_start = (uint16_t)width, .hsync_end = (uint16_t)width, .htotal = (uint16_t)width,
                                  .vsync_start = (uint16_t)height, .vsync_end = (uint16_t)height, .vtotal = (uint16_t)height,
                                  .name_len = (uint16_t)length};
    xcb_randr_create_mode_reply_t *made =
        xcb_randr_create_mode_reply(x, xcb_randr_create_mode(x, root, info, (uint32_t)length, name), NULL);
    if (!made) return 0;
    xcb_randr_mode_t mode = made->mode;
    free(made);
    xcb_randr_add_output_mode(x, output, mode);
    return mode;
}

/* Removes the modes made for earlier sizes. X refuses to remove the one it started with. */
static void forget_others(xcb_connection_t *x, const xcb_randr_get_screen_resources_current_reply_t *have,
                          xcb_randr_output_t output, xcb_randr_mode_t keep) {
    xcb_randr_mode_info_iterator_t each = xcb_randr_get_screen_resources_current_modes_iterator(have);
    for (; each.rem; xcb_randr_mode_info_next(&each)) {
        if (each.data->id == keep) continue;
        xcb_randr_delete_output_mode(x, output, each.data->id);
        xcb_randr_destroy_mode(x, each.data->id);
    }
}

/* Gives a virtual display this size. An empty cookie leaves the login to libxcb. Returns 0 if the display
 * has the size in the end, and -1 if not. */
int32_t rk_resize(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies, uint32_t width, uint32_t height) {
    char text[256];
    if (n == 0 || n >= sizeof text) return -1;
    memcpy(text, name, n);
    text[n] = 0;
    char kind[] = "MIT-MAGIC-COOKIE-1";
    xcb_auth_info_t pass = {.namelen = sizeof kind - 1, .name = kind, .datalen = (int)cookies, .data = (char *)cookie};
    xcb_connection_t *x = xcb_connect_to_display_with_auth_info(text, cookies ? &pass : NULL, NULL);
    int32_t result = -1;
    xcb_randr_get_screen_resources_current_reply_t *have = NULL;
    xcb_get_geometry_reply_t *now = NULL;
    if (xcb_connection_has_error(x)) goto done;
    const xcb_query_extension_reply_t *randr = xcb_get_extension_data(x, &xcb_randr_id);
    if (!randr || !randr->present) goto done;
    free(xcb_randr_query_version_reply(x, xcb_randr_query_version(x, 1, 3), NULL));
    xcb_window_t root = xcb_setup_roots_iterator(xcb_get_setup(x)).data->root;
    /* Programs must not see the steps in between. */
    xcb_grab_server(x);
    have = xcb_randr_get_screen_resources_current_reply(x, xcb_randr_get_screen_resources_current(x, root), NULL);
    now = xcb_get_geometry_reply(x, xcb_get_geometry(x, root), NULL);
    if (!have || !now || have->num_outputs != 1 || have->num_crtcs != 1) goto done;
    xcb_randr_output_t output = *xcb_randr_get_screen_resources_current_outputs(have);
    xcb_randr_crtc_t crtc = *xcb_randr_get_screen_resources_current_crtcs(have);
    xcb_randr_mode_t mode = mode_of(x, root, have, output, width, height);
    if (!mode) goto done;
    /* The screen has to hold the old mode until the new one is set, and then the new one. */
    uint32_t wide = now->width > width ? now->width : width, high = now->height > height ? now->height : height;
    if (wide != now->width || high != now->height) set_screen(x, root, wide, high);
    free(xcb_randr_set_crtc_config_reply(x, xcb_randr_set_crtc_config(x, crtc, XCB_CURRENT_TIME, XCB_CURRENT_TIME, 0, 0, mode,
                                                                     XCB_RANDR_ROTATION_ROTATE_0, 1, &output), NULL));
    set_screen(x, root, width, height);
    forget_others(x, have, output, mode);
    free(now);
    now = xcb_get_geometry_reply(x, xcb_get_geometry(x, root), NULL);
    if (now && now->width == width && now->height == height) result = 0;
done:
    free(have);
    free(now);
    xcb_disconnect(x);
    return result;
}
