/* Stands in for printer_shim.c where there is no CUPS: opening always fails. */
#include <stddef.h>
#include <stdint.h>

void *rprn_open(const uint8_t *filter, size_t filter_len) { (void)filter; (void)filter_len; return NULL; }
int32_t rprn_state(void *c) { (void)c; return -1; }
uint64_t rprn_count(void *c) { (void)c; return 0; }
uint64_t rprn_name(void *c, uint64_t index, uint8_t *out, uint64_t cap) {
    (void)c; (void)index; (void)out; (void)cap;
    return 0;
}
int32_t rprn_is_default(void *c, uint64_t index) { (void)c; (void)index; return 0; }
uint64_t rprn_error(void *c, uint8_t *out, uint64_t cap) { (void)c; (void)out; (void)cap; return 0; }
uint32_t rprn_job_open(void *c, uint64_t printer_index) { (void)c; (void)printer_index; return 0; }
int64_t rprn_job_write(void *c, uint32_t job_id, const uint8_t *data, size_t len) {
    (void)c; (void)job_id; (void)data; (void)len;
    return -2;
}
int32_t rprn_job_close(void *c, uint32_t job_id) { (void)c; (void)job_id; return -2; }
void rprn_job_cancel_all(void *c) { (void)c; }
void rprn_close(void *c) { (void)c; }
