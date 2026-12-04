#include <stdint.h>
#include <stddef.h>
typedef struct alac_ctx alac_ctx;
alac_ctx *alac_create(const uint8_t *c, uint32_t n) { (void)c; (void)n; return NULL; }
void alac_destroy(alac_ctx *c) { (void)c; }
uint32_t alac_sample_rate(const alac_ctx *c) { (void)c; return 0; }
uint32_t alac_channels(const alac_ctx *c) { (void)c; return 0; }
uint32_t alac_bit_depth(const alac_ctx *c) { (void)c; return 0; }
uint32_t alac_frames_per_packet(const alac_ctx *c) { (void)c; return 0; }
uint32_t alac_decode_packet(alac_ctx *c, const uint8_t *p, uint32_t n, void *o) { (void)c; (void)p; (void)n; (void)o; return 0; }
