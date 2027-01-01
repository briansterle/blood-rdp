/* Stands in for selection_shim.c where there is no X11: opening always fails. */
#include <stddef.h>
#include <stdint.h>

void *rx_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies, uint64_t text_limit, uint64_t picture_limit,
              uint64_t files_limit) {
    (void)name; (void)n; (void)cookie; (void)cookies; (void)text_limit; (void)picture_limit; (void)files_limit;
    return NULL;
}
void rx_close(void *s) { (void)s; }
int32_t rx_fd(void *s) { (void)s; return -1; }
int32_t rx_wait(void *s, int32_t timeout_ms) { (void)s; (void)timeout_ms; return -1; }
void rx_wake(void *s) { (void)s; }
int64_t rx_poll(void *s) { (void)s; return -1; }
uint64_t rx_copy(void *s, uint8_t *out, size_t cap) {
    (void)s; (void)out; (void)cap;
    return 0;
}
uint32_t rx_kind(void *s) { (void)s; return 0; }
void rx_set(void *s, uint32_t kind, const uint8_t *data, size_t n, const uint8_t *more, size_t m) {
    (void)s; (void)kind; (void)data; (void)n; (void)more; (void)m;
}
void rx_promise(void *s) { (void)s; }
int32_t rx_is_wanted(void *s) { (void)s; return 0; }
void rx_refuse(void *s) { (void)s; }
