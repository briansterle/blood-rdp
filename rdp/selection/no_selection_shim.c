/* Stands in for selection_shim.c where there is no X11: opening always fails. */
#include <stddef.h>
#include <stdint.h>

void *rx_open(const uint8_t *name, size_t n, uint64_t limit) {
    (void)name; (void)n; (void)limit;
    return NULL;
}
void rx_close(void *s) { (void)s; }
int32_t rx_fd(void *s) { (void)s; return -1; }
int64_t rx_poll(void *s) { (void)s; return -1; }
uint64_t rx_copy(void *s, uint8_t *out, size_t cap) {
    (void)s; (void)out; (void)cap;
    return 0;
}
void rx_set(void *s, const uint8_t *text, size_t n) { (void)s; (void)text; (void)n; }
