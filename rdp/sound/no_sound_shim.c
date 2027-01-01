/* Stub capture backend on platforms without libpulse. */
#include <stdint.h>
#include <stdlib.h>

typedef struct rs_hub rs_hub;
typedef struct rs_listener rs_listener;

rs_hub *rp_open(void) { return NULL; }
void rp_close(rs_hub *h) { (void)h; }
int32_t rp_ready(rs_hub *h) { (void)h; return 0; }
rs_listener *rp_listen(rs_hub *h) { (void)h; return NULL; }
void rp_listener_close(rs_listener *l) { (void)l; }
int32_t rp_listener_fd(rs_listener *l) { (void)l; return -1; }
uint64_t rp_listener_read(rs_listener *l, uint8_t *out, size_t cap, int32_t *closed) {
    (void)l; (void)out; (void)cap;
    if (closed) *closed = 0;
    return 0;
}
