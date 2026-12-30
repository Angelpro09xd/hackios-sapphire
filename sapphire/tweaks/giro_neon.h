// A picture turned a quarter clockwise and brought to another size at once (2 taps each way), row by row in strips that stay in the
// cache: a plane of 1 byte a point (Y) or 2 (CbCr). VideoToolbox's own turn, by vImage: 11 to 21 ms on three processors for the
// Camera's preview; this: a few on one.
#include <arm_neon.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define GN_STRIP 64
static inline void gn_mix(uint8_t *o, const uint8_t *a, const uint8_t *b, unsigned w, size_t n) {      // o = a * (32 - w) + b * w, over 32
	size_t i = 0; if (w == 0) { memcpy(o, a, n); return; } const uint8x8_t wa = vdup_n_u8(32 - w), wb = vdup_n_u8(w);
	for (; i + 16 <= n; i += 16) { uint8x16_t x = vld1q_u8(a + i), y = vld1q_u8(b + i); uint16x8_t l = vmlal_u8(vmull_u8(vget_low_u8(x), wa), vget_low_u8(y), wb), h = vmlal_u8(vmull_u8(vget_high_u8(x), wa), vget_high_u8(y), wb); vst1q_u8(o + i, vcombine_u8(vrshrn_n_u16(l, 5), vrshrn_n_u16(h, 5))); }
	for (; i < n; i++) o[i] = (a[i] * (32 - w) + b[i] * w + 16) >> 5; }
static inline void gn_t8(const uint8_t *s, size_t ss, uint8_t *d, size_t ds) {                          // 8x8 bytes: rows become columns
	uint8x8x2_t a = vtrn_u8(vld1_u8(s), vld1_u8(s + ss)), b = vtrn_u8(vld1_u8(s + 2 * ss), vld1_u8(s + 3 * ss)), c = vtrn_u8(vld1_u8(s + 4 * ss), vld1_u8(s + 5 * ss)), e = vtrn_u8(vld1_u8(s + 6 * ss), vld1_u8(s + 7 * ss));
	uint16x4x2_t p = vtrn_u16(vreinterpret_u16_u8(a.val[0]), vreinterpret_u16_u8(b.val[0])), q = vtrn_u16(vreinterpret_u16_u8(a.val[1]), vreinterpret_u16_u8(b.val[1])), r = vtrn_u16(vreinterpret_u16_u8(c.val[0]), vreinterpret_u16_u8(e.val[0])), t = vtrn_u16(vreinterpret_u16_u8(c.val[1]), vreinterpret_u16_u8(e.val[1]));
	uint32x2x2_t k0 = vtrn_u32(vreinterpret_u32_u16(p.val[0]), vreinterpret_u32_u16(r.val[0])), k1 = vtrn_u32(vreinterpret_u32_u16(q.val[0]), vreinterpret_u32_u16(t.val[0])), k2 = vtrn_u32(vreinterpret_u32_u16(p.val[1]), vreinterpret_u32_u16(r.val[1])), k3 = vtrn_u32(vreinterpret_u32_u16(q.val[1]), vreinterpret_u32_u16(t.val[1]));
	vst1_u8(d, vreinterpret_u8_u32(k0.val[0])); vst1_u8(d + ds, vreinterpret_u8_u32(k1.val[0])); vst1_u8(d + 2 * ds, vreinterpret_u8_u32(k2.val[0])); vst1_u8(d + 3 * ds, vreinterpret_u8_u32(k3.val[0]));
	vst1_u8(d + 4 * ds, vreinterpret_u8_u32(k0.val[1])); vst1_u8(d + 5 * ds, vreinterpret_u8_u32(k1.val[1])); vst1_u8(d + 6 * ds, vreinterpret_u8_u32(k2.val[1])); vst1_u8(d + 7 * ds, vreinterpret_u8_u32(k3.val[1])); }
static inline void gn_t4(const uint8_t *s, size_t ss, uint8_t *d, size_t ds) {                          // 4x4 points of 2 bytes
	uint16x4x2_t a = vtrn_u16(vreinterpret_u16_u8(vld1_u8(s)), vreinterpret_u16_u8(vld1_u8(s + ss))), b = vtrn_u16(vreinterpret_u16_u8(vld1_u8(s + 2 * ss)), vreinterpret_u16_u8(vld1_u8(s + 3 * ss)));
	uint32x2x2_t p = vtrn_u32(vreinterpret_u32_u16(a.val[0]), vreinterpret_u32_u16(b.val[0])), q = vtrn_u32(vreinterpret_u32_u16(a.val[1]), vreinterpret_u32_u16(b.val[1]));
	vst1_u8(d, vreinterpret_u8_u32(p.val[0])); vst1_u8(d + ds, vreinterpret_u8_u32(q.val[0])); vst1_u8(d + 2 * ds, vreinterpret_u8_u32(p.val[1])); vst1_u8(d + 3 * ds, vreinterpret_u8_u32(q.val[1])); }
// (SS and DS may be negative: the rows from the last to the first)
// the source's points [x0, x0 + sw) by [0, sh) (of a plane TOTAL wide), to dw by dh; false: not enough memory, nothing done
static bool gn_turn(const uint8_t *s, ptrdiff_t ss, size_t x0, size_t sw, size_t sh, uint8_t *d, ptrdiff_t ds, size_t dw, size_t dh, size_t bpp) {
	const size_t dw8 = (dw + 7) & ~(size_t)7, row = dw8 * bpp + 64; uint8_t *T = NULL, *R = NULL; uint32_t *at = malloc(dw * 4); bool ok = false;
	if (posix_memalign((void **)&T, 64, dw8 * GN_STRIP * bpp + 64) || posix_memalign((void **)&R, 64, row * (GN_STRIP + 1)) || !at) goto out;
	for (size_t x = 0; x < dw; x++) { int64_t c = ((int64_t)(2 * x + 1) * (int64_t)sh * 32) / (int64_t)(2 * dw) - 16; if (c < 0) c = 0; if (c > (int64_t)(sh - 1) * 32) c = (int64_t)(sh - 1) * 32; at[x] = (uint32_t)c; }
	size_t y = 0;                                                                     // (R's row 0: the last of the strip before; row k + 1: the strip's column k)
	for (size_t k = 0; k < sw && y < dh; k += GN_STRIP) { const size_t n = sw - k < GN_STRIP ? sw - k : GN_STRIP; const uint8_t *p = s + (x0 + k) * bpp;
		for (size_t x = 0; x < dw; x++) { const size_t i = at[x] >> 5; const uint8_t *a = p + (ptrdiff_t)(sh - 1 - i) * ss, *b = i + 1 < sh ? a - ss : a; gn_mix(T + x * GN_STRIP * bpp, a, b, at[x] & 31, n * bpp); }
		for (size_t x = dw; x < dw8; x++) memcpy(T + x * GN_STRIP * bpp, T + (dw - 1) * GN_STRIP * bpp, n * bpp);
		if (k) memcpy(R, R + GN_STRIP * row, dw * bpp);
		if (bpp == 1) { for (size_t c = 0; c < n; c += 8) for (size_t x = 0; x < dw8; x += 8) gn_t8(T + x * GN_STRIP + c, GN_STRIP, R + (c + 1) * row + x, row); }
		else for (size_t c = 0; c < n; c += 4) for (size_t x = 0; x < dw8; x += 4) gn_t4(T + (x * GN_STRIP + c) * 2, GN_STRIP * 2, R + (c + 1) * row + x * 2, row);
		for (; y < dh; y++) { int64_t c = ((int64_t)(2 * y + 1) * (int64_t)sw * 32) / (int64_t)(2 * dh) - 16; if (c < 0) c = 0; if (c > (int64_t)(sw - 1) * 32) c = (int64_t)(sw - 1) * 32;
			const size_t i = (size_t)c >> 5, j = i + 1 < sw ? i + 1 : i; if (j >= k + n) break; gn_mix(d + (ptrdiff_t)y * ds, R + (i + 1 - k) * row, R + (j + 1 - k) * row, c & 31, dw * bpp); } }
	ok = y == dh;
out:	free(T); free(R); free(at); return ok; }
