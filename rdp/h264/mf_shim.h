/* What `mf_shim.c` has for `h264_shim.c`. Elsewhere than on Windows there is nothing behind it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A decoded picture in three planes, the last two at half the size each way. */
typedef struct rh_picture { const uint8_t *plane[3]; uint32_t stride, half_stride, width, height; } rh_picture;
typedef struct rh_mf_encoder rh_mf_encoder;
typedef struct rh_mf_decoder rh_mf_decoder;

#if defined(_WIN32)
/* NULL if this Windows has no Media Foundation. Sizes are multiples of 16. */
rh_mf_encoder *rh_mf_encoder_open(uint32_t width, uint32_t height, uint32_t quantizer, uint32_t threads);
void rh_mf_encoder_close(rh_mf_encoder *e);
int32_t rh_mf_set_quantizer(rh_mf_encoder *e, uint32_t quantizer);
int64_t rh_mf_encode(rh_mf_encoder *e, const uint8_t *planes, size_t count);
int32_t rh_mf_take(rh_mf_encoder *e, uint8_t *out, size_t count);
/* One for each stream. */
rh_mf_decoder *rh_mf_decoder_open(void);
void rh_mf_decoder_close(rh_mf_decoder *d);
/* Returns 1 and the picture, which stays until the next call, 0 if the stream needs more data, or -1. */
int32_t rh_mf_decode(rh_mf_decoder *d, const uint8_t *data, size_t size, rh_picture *picture);
#else
static inline rh_mf_encoder *rh_mf_encoder_open(uint32_t w, uint32_t h, uint32_t q, uint32_t t) { (void)w; (void)h; (void)q; (void)t; return NULL; }
static inline void rh_mf_encoder_close(rh_mf_encoder *e) { (void)e; }
static inline int32_t rh_mf_set_quantizer(rh_mf_encoder *e, uint32_t q) { (void)e; (void)q; return -1; }
static inline int64_t rh_mf_encode(rh_mf_encoder *e, const uint8_t *p, size_t n) { (void)e; (void)p; (void)n; return -1; }
static inline int32_t rh_mf_take(rh_mf_encoder *e, uint8_t *o, size_t n) { (void)e; (void)o; (void)n; return -1; }
static inline rh_mf_decoder *rh_mf_decoder_open(void) { return NULL; }
static inline void rh_mf_decoder_close(rh_mf_decoder *d) { (void)d; }
static inline int32_t rh_mf_decode(rh_mf_decoder *d, const uint8_t *b, size_t n, rh_picture *p) { (void)d; (void)b; (void)n; (void)p; return -1; }
#endif
