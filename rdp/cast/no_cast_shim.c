/* Stands in for cast_shim.c where there is no PipeWire: opening always fails. */
#include <stddef.h>
#include <stdint.h>

typedef struct cast cast;

cast *rc_open(int32_t remote, uint32_t node, uint32_t width, uint32_t height, uint32_t scale, int32_t ms) {
    (void)remote; (void)node; (void)width; (void)height; (void)scale; (void)ms;
    return NULL;
}
void rc_close(cast *c) { (void)c; }
int32_t rc_fd(cast *c) { (void)c; return -1; }
uint32_t rc_width(cast *c) { (void)c; return 0; }
uint32_t rc_height(cast *c) { (void)c; return 0; }
int64_t rc_changes(cast *c, uint32_t *out, size_t n) { (void)c; (void)out; (void)n; return -1; }
void rc_grab(cast *c, const uint32_t *rects, size_t n, uint32_t *pixels, size_t room) { (void)c; (void)rects; (void)n; (void)pixels; (void)room; }
int32_t rc_pointer(cast *c, uint32_t *head, size_t heads, uint32_t *pixels, size_t n) { (void)c; (void)head; (void)heads; (void)pixels; (void)n; return 0; }
