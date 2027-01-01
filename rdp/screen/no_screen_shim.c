/* Stands in for screen_shim.c where there is no X11: opening always fails. */
#include <stddef.h>
#include <stdint.h>

void *rs_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies) {
    (void)name; (void)n; (void)cookie; (void)cookies;
    return NULL;
}
void rs_close(void *s) { (void)s; }
int32_t rs_fd(void *s) { (void)s; return -1; }
int32_t rs_wait(void *s, int32_t timeout_ms) { (void)s; (void)timeout_ms; return -1; }
void rs_wake(void *s) { (void)s; }
void rs_wheel(void *s, int32_t delta, int32_t horizontal) { (void)s; (void)delta; (void)horizontal; }
uint32_t rs_width(void *s) { (void)s; return 0; }
uint32_t rs_height(void *s) { (void)s; return 0; }
int64_t rs_collect(void *s, uint32_t *rects, size_t n) { (void)s; (void)rects; (void)n; return -1; }
int32_t rs_cursor(void *s, uint32_t *head, size_t heads, uint32_t *pixels, size_t count) {
    (void)s; (void)head; (void)heads; (void)pixels; (void)count;
    return 0;
}
int32_t rs_grab(void *s, const uint32_t *rects, size_t n, uint32_t *pixels, size_t count) {
    (void)s; (void)rects; (void)n; (void)pixels; (void)count;
    return -1;
}
void rs_key(void *s, uint32_t code, int32_t down) { (void)s; (void)code; (void)down; }
void rs_button(void *s, uint32_t button, int32_t down) { (void)s; (void)button; (void)down; }
void rs_move(void *s, int32_t x, int32_t y) { (void)s; (void)x; (void)y; }
void rs_locks(void *s, int32_t num, int32_t caps) { (void)s; (void)num; (void)caps; }
void rs_unicode(void *s, uint32_t unit) { (void)s; (void)unit; }
void rs_flush(void *s) { (void)s; }
