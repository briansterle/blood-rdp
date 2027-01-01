/* Without PipeWire, no program gets to record a client. */
#include <stddef.h>
#include <stdint.h>

typedef struct rmic rmic;

rmic *rmic_open(const uint8_t *owner, size_t n, uint32_t rate, uint32_t channels) {
    (void)owner; (void)n; (void)rate; (void)channels;
    return NULL;
}
void rmic_close(rmic *m) { (void)m; }
int32_t rmic_fd(rmic *m) { (void)m; return -1; }
int32_t rmic_failed(rmic *m) { (void)m; return 1; }
int32_t rmic_recording(rmic *m) { (void)m; return 0; }
void rmic_write(rmic *m, const uint8_t *pcm, size_t n) { (void)m; (void)pcm; (void)n; }
