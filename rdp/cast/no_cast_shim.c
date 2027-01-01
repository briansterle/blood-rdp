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
int32_t rc_take(cast *c) { (void)c; return -1; }
int32_t rc_hold(cast *c, size_t room) { (void)c; (void)room; return 0; }
void rc_renew(cast *c, uint32_t top, uint32_t *pixels, size_t n) { (void)c; (void)top; (void)pixels; (void)n; }
int64_t rc_renewed(cast *c, uint32_t *out, size_t n) { (void)c; (void)out; (void)n; return 0; }
int32_t rc_pointer(cast *c, uint32_t *head, size_t heads, uint32_t *pixels, size_t n) { (void)c; (void)head; (void)heads; (void)pixels; (void)n; return 0; }
