/* Stands in for selection_shim.c where there is no X11: opening always fails. */
#include <stddef.h>
#include <stdint.h>

void *rx_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies, uint64_t text_limit, uint64_t picture_limit) {
    (void)name; (void)n; (void)cookie; (void)cookies; (void)text_limit; (void)picture_limit;
    return NULL;
}
void rx_close(void *s) { (void)s; }
int32_t rx_fd(void *s) { (void)s; return -1; }
int64_t rx_poll(void *s) { (void)s; return -1; }
uint64_t rx_copy(void *s, uint8_t *out, size_t cap) {
    (void)s; (void)out; (void)cap;
    return 0;
}
int32_t rx_has_picture(void *s) { (void)s; return 0; }
void rx_set(void *s, const uint8_t *data, size_t n, int32_t picture) { (void)s; (void)data; (void)n; (void)picture; }
void rx_promise(void *s) { (void)s; }
int32_t rx_is_wanted(void *s) { (void)s; return 0; }
void rx_refuse(void *s) { (void)s; }
