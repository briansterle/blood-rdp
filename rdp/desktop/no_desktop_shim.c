/* Stands in for desktop_shim.c where there is no X11: every call fails. */
#include <stddef.h>
#include <stdint.h>

int32_t rk_adopt(void) { return -1; }
int32_t rk_watch(void) { return -1; }
int32_t rk_told_to_stop(int32_t fd) { (void)fd; return 1; }
int64_t rk_reap(void) { return -1; }
void rk_signal(uint32_t pid, int32_t number) { (void)pid; (void)number; }
int32_t rk_resize(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies, uint32_t width, uint32_t height) {
    (void)name; (void)n; (void)cookie; (void)cookies; (void)width; (void)height;
    return -1;
}
int32_t rk_set_monitors(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies,
                        const int32_t *rects, size_t cap) {
    (void)name; (void)n; (void)cookie; (void)cookies; (void)rects; (void)cap;
    return -1;
}
