/*
 * A photograph of every one of the sensor's pixels -- 12000x9000 from the main camera, 4656x3496 from the front one -- made from
 * the kernel's whole frame (/dev/darwin-camera-still) straight to a JPEG file, a strip at a time and the strips side by side: the
 * frame as pixels would be 162 MB more.
 *
 * Each pixel has one colour. The other two are not sought at its size: the differences of red and blue to green are taken a
 * period of the colours at a time (2x2 pixels, 4x4 where the sensor gives them in fours), smoothed, and what a pixel says less
 * its own colour's difference is the green there, at full size. Colour is kept at a quarter of the pixels by the file anyway.
 */
#include "camera_full.h"
#include <math.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#ifdef __clang__
#pragma clang fp reassociate(on) contract(fast)
#endif

#define STRIP   64              /* the picture's rows made at a time (whole MCU rows) */
#define MARGIN  32              /* the frame's rows wanted above and below them */
#define ROWS    (STRIP + 2 * MARGIN + 8)
#define TILE    512             /* the picture's columns made at a time: their planes stay in the processor's cache */
#define WIDE    (TILE + 2 * MARGIN + 8)

/* ---- the JPEG's side ---------------------------------------------------------------------------------- */

static const uint8_t zigzag[64] = { 0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7,
	14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55,
	62, 63 };
static const uint8_t quant_y[64] = { 16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17,
	22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72,
	92, 95, 98, 112, 100, 103, 99 };
static const uint8_t quant_c[64] = { 17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66,
	99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99 };
static const uint8_t dc_y_n[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1 }, dc_c_n[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static const uint8_t dc_v[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t ac_y_n[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t ac_y_v[162] = { 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22,
	0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a,
	0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46,
	0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74,
	0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
	0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
	0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
	0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa };
static const uint8_t ac_c_n[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t ac_c_v[162] = { 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13,
	0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24,
	0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
	0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73,
	0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
	0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2,
	0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6,
	0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa };

struct code { uint16_t bits[256]; uint8_t len[256]; };

static void
make_code(struct code *c, const uint8_t n[16], const uint8_t *v)
{
	unsigned at = 0, k = 0;

	memset(c, 0, sizeof(*c));
	for (unsigned l = 1; l <= 16; l++, at <<= 1) {
		for (unsigned i = 0; i < n[l - 1]; i++, k++, at++) {
			c->bits[v[k]] = (uint16_t)at;
			c->len[v[k]] = (uint8_t)l;
		}
	}
}

struct bytes { uint8_t *p; size_t n, most; bool failed; };

static bool
room(struct bytes *b, size_t more)
{
	if (b->n + more > b->most) {
		size_t most = (b->most + more) * 3 / 2 + 4096;
		uint8_t *p = b->failed ? NULL : realloc(b->p, most);

		if (p == NULL) {
			b->failed = true;
			return false;
		}
		b->p = p;
		b->most = most;
	}
	return true;
}

struct bits { struct bytes *out; uint64_t acc; int n; };

static inline void
put(struct bits *b, uint32_t v, int n)
{
	b->acc = b->acc << n | v;
	b->n += n;
	while (b->n >= 8) {
		uint8_t c = (uint8_t)(b->acc >> (b->n - 8));

		b->out->p[b->out->n++] = c;
		if (c == 0xff) {
			b->out->p[b->out->n++] = 0;
		}
		b->n -= 8;
	}
}

/* AAN's transform, eight at a time (the compiler makes vectors of the inner loops); its scale is in the divisors */
static void
transform(float d[8][8])
{
	for (int pass = 0; pass < 2; pass++) {
		float t[8][8];

		for (int i = 0; i < 8; i++) {
			const float s0 = d[0][i] + d[7][i], s7 = d[0][i] - d[7][i], s1 = d[1][i] + d[6][i], s6 = d[1][i] - d[6][i];
			const float s2 = d[2][i] + d[5][i], s5 = d[2][i] - d[5][i], s3 = d[3][i] + d[4][i], s4 = d[3][i] - d[4][i];
			const float a0 = s0 + s3, a3 = s0 - s3, a1 = s1 + s2, a2 = s1 - s2, z1 = (a2 + a3) * 0.707106781f;
			const float b0 = s4 + s5, b1 = s5 + s6, b2 = s6 + s7, z5 = (b0 - b2) * 0.382683433f;
			const float z2 = 0.541196100f * b0 + z5, z4 = 1.306562965f * b2 + z5, z3 = b1 * 0.707106781f, z11 = s7 + z3, z13 = s7 - z3;

			t[0][i] = a0 + a1; t[4][i] = a0 - a1; t[2][i] = a3 + z1; t[6][i] = a3 - z1;
			t[5][i] = z13 + z2; t[3][i] = z13 - z2; t[1][i] = z11 + z4; t[7][i] = z11 - z4;
		}
		for (int i = 0; i < 8; i++) {
			for (int j = 0; j < 8; j++) {
				d[i][j] = t[j][i];
			}
		}
	}
}

static void
block(struct bits *b, const uint8_t *p, size_t stride, const float divide[64], int *dc, const struct code *dcc, const struct code *acc)
{
	float d[8][8], *f = &d[0][0];
	int16_t q[64];
	int last = 0, run = 0, v, n;

	for (int y = 0; y < 8; y++) {
		for (int x = 0; x < 8; x++) {
			d[y][x] = (float)p[y * stride + x] - 128;
		}
	}
	transform(d);
	for (int i = 0; i < 64; i++) {
		q[i] = (int16_t)lrintf(f[i] * divide[i]);
	}
	v = q[0] - *dc;
	*dc = q[0];
	n = v ? 32 - __builtin_clz((unsigned)abs(v)) : 0;
	put(b, dcc->bits[n], dcc->len[n]);
	put(b, (uint32_t)(v < 0 ? v - 1 : v) & ((1u << n) - 1), n);
	for (int i = 63; i > 0 && last == 0; i--) {
		last = q[zigzag[i]] != 0 ? i : 0;
	}
	for (int i = 1; i <= last; i++) {
		if ((v = q[zigzag[i]]) == 0) {
			run++;
			continue;
		}
		for (; run > 15; run -= 16) {
			put(b, acc->bits[0xf0], acc->len[0xf0]);
		}
		n = 32 - __builtin_clz((unsigned)abs(v));
		n = n > 10 ? (v = v < 0 ? -1023 : 1023, 10) : n;
		put(b, acc->bits[run << 4 | n], acc->len[run << 4 | n]);
		put(b, (uint32_t)(v < 0 ? v - 1 : v) & ((1u << n) - 1), n);
		run = 0;
	}
	if (last != 63) {
		put(b, acc->bits[0], acc->len[0]);
	}
}

/* ---- the picture ---------------------------------------------------------------------------------------- */

struct work {
	const struct full_picture *p;
	uint32_t x0, y0, w, h;          /* the part of the frame shown */
	uint32_t mcus, strips, next;
	int quad, radius;
	float noise_a, noise_b;         /* the variance of green, in the working scale: a * level + b */
	struct code dc[2], ac[2];
	float divide[2][64];
	struct bytes *out;
	bool failed;
};

/* the sums of N values from OF, each of 2 r + 1 around it (the ends' own repeated) */
static void
across(const float *of, float *to, int n, int r)
{
	float s = of[0] * (float)(r + 1);

	for (int i = 1; i <= r; i++) {
		s += of[i < n ? i : n - 1];
	}
	for (int i = 0; i < n; i++) {
		to[i] = s;
		s += of[i + r + 1 < n ? i + r + 1 : n - 1] - of[i - r > 0 ? i - r : 0];
	}
}

/* a plane's means of (2 r + 1) squared, w x h */
static void
box(float *plane, float *tmp, int w, int h, int r)
{
	const float k = 1.0f / (float)((2 * r + 1) * (2 * r + 1));
	float *sum = tmp + (size_t)w * h;

	for (int y = 0; y < h; y++) {
		across(plane + (size_t)y * w, tmp + (size_t)y * w, w, r);
	}
	for (int x = 0; x < w; x++) {
		sum[x] = tmp[x] * (float)(r + 1);
	}
	for (int i = 1; i <= r; i++) {
		const float *a = tmp + (size_t)(i < h ? i : h - 1) * w;

		for (int x = 0; x < w; x++) {
			sum[x] += a[x];
		}
	}
	for (int y = 0; y < h; y++) {
		const float *in = tmp + (size_t)(y + r + 1 < h ? y + r + 1 : h - 1) * w, *gone = tmp + (size_t)(y - r > 0 ? y - r : 0) * w;
		float *to = plane + (size_t)y * w;

		for (int x = 0; x < w; x++) {
			to[x] = sum[x] * k;
			sum[x] += in[x] - gone[x];
		}
	}
}

/* the gain of a colour along a row of the frame: the white balance's, more light, the lens's shading */
static void
row_gain(const struct isp *isp, const struct darwin_camera_frame *f, int c, uint32_t row, uint32_t x0, uint32_t w, float *to)
{
	const float k = isp->wb[c] * isp->digital * 4;

	if (!isp->lsc.on) {
		for (uint32_t x = 0; x < w; x++) {
			to[x] = k;
		}
		return;
	}
	const float v = (float)row / (float)(f->height - 1) * (LSC_H - 1), step = (float)(LSC_W - 1) / (float)(f->width - 1);
	const int j = v >= LSC_H - 1 ? LSC_H - 2 : (int)v;
	const float fv = v - (float)j;
	uint32_t x = 0;

	while (x < w) {
		float u = (float)(x0 + x) * step;
		const int i = u >= LSC_W - 1 ? LSC_W - 2 : (int)u;
		const float a = isp->lsc.gain[c][j][i] * (1 - fv) + isp->lsc.gain[c][j + 1][i] * fv;
		const float b = isp->lsc.gain[c][j][i + 1] * (1 - fv) + isp->lsc.gain[c][j + 1][i + 1] * fv;
		uint32_t end = (uint32_t)ceilf((float)(i + 1) / step) - x0;

		end = i == LSC_W - 2 || end > w ? w : end <= x ? x + 1 : end;
		for (uint32_t n = 0; n < end - x; n++) {
			to[x + n] = k * (a + (b - a) * (u - (float)i + (float)n * step));
		}
		x = end;
	}
}

/* the picture's rows from TOP (STRIP of them) as Y (w x STRIP) and colour (half each way), padded to whole MCUs */
static void
tile(struct work *k, uint32_t top, uint32_t left, float *mem, const uint8_t *raw, uint8_t *yy, uint8_t *cc[2]);

static bool
strip(struct work *k, uint32_t top, float *mem, uint8_t *raw, uint8_t *yy, uint8_t *cc[2])
{
	const struct darwin_camera_frame *f = &k->p->frame;
	const uint32_t P = 2 * (uint32_t)k->quad, rows = k->h - top < STRIP ? k->h - top : STRIP, full = k->mcus * 16, crows = rows / 2, w = k->w;
	const uint32_t first = k->p->turned ? k->y0 + k->h - top - rows : k->y0 + top, from = first < MARGIN ? 0 : (first - MARGIN) / P * P;
	uint32_t to = first + rows + MARGIN;

	to = (to > f->height ? f->height : to) / P * P;
	if (!k->p->read(k->p->context, (uint64_t)from * f->stride, raw, (size_t)(to - from) * f->stride)) {
		return false;
	}
	for (uint32_t x = 0; x < w; x += TILE) {
		tile(k, top, x, mem, raw, yy, cc);
	}
	for (uint32_t y = 0; y < rows; y++) {
		memset(yy + (size_t)y * full + w, yy[(size_t)y * full + w - 1], full - w);
	}
	for (uint32_t y = rows; y < STRIP; y++) {
		memcpy(yy + (size_t)y * full, yy + (size_t)(rows - 1) * full, full);
	}
	for (int c = 0; c < 2; c++) {
		for (uint32_t y = 0; y < crows; y++) {
			memset(cc[c] + (size_t)y * full / 2 + w / 2, cc[c][(size_t)y * full / 2 + w / 2 - 1], full / 2 - w / 2);
		}
		for (uint32_t y = crows; y < STRIP / 2; y++) {
			memcpy(cc[c] + (size_t)y * full / 2, cc[c] + (size_t)(crows - 1) * full / 2, full / 2);
		}
	}
	return true;
}

/* LEFT: the first of its columns, from the frame's side */
static void
tile(struct work *k, uint32_t top, uint32_t left, float *restrict mem, const uint8_t *raw, uint8_t *restrict yy, uint8_t *cc[2])
{
	const struct full_picture *p = k->p;
	const struct darwin_camera_frame *f = &p->frame;
	const struct isp *isp = p->isp;
	const int P = 2 * k->quad;
	/* (its columns, and as many as there are of MARGIN on each side) */
	const int lm = left != 0 ? MARGIN : 0, mine = (int)(k->w - left < TILE ? k->w - left : TILE);
	const int w = lm + mine + (left + (uint32_t)mine < k->w ? MARGIN : 0), gw = w / P;
	const uint32_t x0 = k->x0 + left - (uint32_t)lm;
	const uint32_t rows = k->h - top < STRIP ? k->h - top : STRIP;
	/* (the frame's own rows: of a picture turned round, those from its other end) */
	const uint32_t first = p->turned ? k->y0 + k->h - top - rows : k->y0 + top;
	const uint32_t from = first < MARGIN ? 0 : (first - MARGIN) / (uint32_t)P * (uint32_t)P;
	uint32_t to = first + rows + MARGIN;

	to = (to > f->height ? f->height : to) / (uint32_t)P * (uint32_t)P;
	const int n = (int)(to - from), gh = n / P;
	const size_t all = (size_t)WIDE * ROWS;
	float *v = mem, *m = v + all, *s2 = m + all, *tmp = s2 + all, *dr = tmp + all + WIDE, *db = dr + all / 4;
	float *gain = db + all / 4;
	/* the period's cells: which colour each is */
	const int red = f->bayer == 0 ? 0 : f->bayer == 1 ? 1 : f->bayer == 2 ? 2 : 3, blue = 3 - red;
	uint8_t colour[4];

	for (int i = 0; i < 4; i++) {
		colour[i] = i == red ? 0 : i == blue ? 2 : 1;
	}
	for (int y = 0; y < n; y++) {
		const uint8_t *r = raw + (size_t)y * f->stride + x0 / 4 * 5;
		const int cy = (y % P) / k->quad;
		float *t = v + (size_t)y * w;

		for (int x = 0; x < w / 4; x++) {
			const uint8_t *q = r + 5 * x;

			for (int i = 0; i < 4; i++) {
				t[4 * x + i] = (float)(q[i] << 2 | (q[4] >> (2 * i) & 3)) - (float)f->black;
			}
		}
		/* (the row's two colours) */
		row_gain(isp, f, colour[cy * 2], from + (uint32_t)y, x0, (uint32_t)w, gain);
		row_gain(isp, f, colour[cy * 2 + 1], from + (uint32_t)y, x0, (uint32_t)w, gain + w);
		if (k->quad == 1) {
			for (int x = 0; x < w; x += 2) {
				t[x] = fminf(t[x] * gain[x], 4095);
				t[x + 1] = fminf(t[x + 1] * gain[w + x + 1], 4095);
			}
		} else {
			for (int x = 0; x < w; x += 4) {
				t[x] = fminf(t[x] * gain[x], 4095);
				t[x + 1] = fminf(t[x + 1] * gain[x + 1], 4095);
				t[x + 2] = fminf(t[x + 2] * gain[w + x + 2], 4095);
				t[x + 3] = fminf(t[x + 3] * gain[w + x + 3], 4095);
			}
		}
	}
	/* a period's colours: red and blue less green */
	for (int j = 0; j < gh; j++) {
		for (int i = 0; i < gw; i++) {
			float sum[3] = { 0, 0, 0 };

			for (int a = 0; a < 4; a++) {
				const float *t = v + (size_t)(j * P + (a >> 1) * k->quad) * w + i * P + (a & 1) * k->quad;

				sum[colour[a]] += k->quad == 1 ? t[0] : (t[0] + t[1] + t[w] + t[w + 1]) * 0.25f;
			}
			sum[1] *= 0.5f;
			dr[(size_t)j * gw + i] = sum[0] - sum[1];
			db[(size_t)j * gw + i] = sum[2] - sum[1];
		}
	}
	/* (colour's noise is in larger spots, and the eye does not miss colour's detail) */
	const int rc = k->quad == 1 ? k->radius < 3 ? 1 + 2 * k->radius : 6 + 2 * (k->radius - 2) : 2 * k->radius - 1;

	box(dr, tmp, gw, gh, rc);
	box(db, tmp, gw, gh, rc);
	/* green at every pixel; its mean and variance around */
	for (int y = 0; y < n; y++) {
		const int cy = (y % P) / k->quad;
		const float *r = dr + (size_t)(y / P) * gw, *b = db + (size_t)(y / P) * gw;
		float *t = v + (size_t)y * w, *mm = m + (size_t)y * w, *ss = s2 + (size_t)y * w;
		const float *of[2];
		static const float none;
		int mul[2];

		for (int i = 0; i < 2; i++) {
			const int c = colour[cy * 2 + i];

			of[i] = c == 0 ? r : c == 2 ? b : &none;
			mul[i] = c != 1;
		}
		if (k->quad == 1) {
			for (int x = 0; x < gw; x++) {
				t[2 * x] -= of[0][x * mul[0]];
				t[2 * x + 1] -= of[1][x * mul[1]];
			}
		} else {
			for (int x = 0; x < gw; x++) {
				const float d0 = of[0][x * mul[0]], d1 = of[1][x * mul[1]];

				t[4 * x] -= d0;
				t[4 * x + 1] -= d0;
				t[4 * x + 2] -= d1;
				t[4 * x + 3] -= d1;
			}
		}
		(void)mm;
		(void)ss;
	}
	/* (a pixel darker or brighter than all eight around it is brought to the nearest of them: the dead, the stuck and the worst noise) */
	for (int y = 0; y < n; y++) {
		const float *t = v + (size_t)y * w, *u = y > 0 ? t - w : t, *d = y < n - 1 ? t + w : t;
		float *mm = m + (size_t)y * w, *ss = s2 + (size_t)y * w;

		mm[0] = t[0];
		mm[w - 1] = t[w - 1];
		for (int x = 1; x < w - 1; x++) {
			const float lo = fminf(fminf(fminf(u[x - 1], u[x]), fminf(u[x + 1], t[x - 1])), fminf(fminf(t[x + 1], d[x - 1]), fminf(d[x], d[x + 1])));
			const float hi = fmaxf(fmaxf(fmaxf(u[x - 1], u[x]), fmaxf(u[x + 1], t[x - 1])), fmaxf(fmaxf(t[x + 1], d[x - 1]), fmaxf(d[x], d[x + 1])));

			mm[x] = t[x] < lo ? lo : t[x] > hi ? hi : t[x];
		}
		for (int x = 0; x < w; x++) {
			ss[x] = mm[x] * mm[x];
		}
	}
	memcpy(v, m, (size_t)n * w * sizeof(*v));
	box(m, tmp, w, n, k->radius);
	box(s2, tmp, w, n, k->radius);
	for (size_t i = 0, e = (size_t)n * w; i < e; i++) {
		const float var = s2[i] - m[i] * m[i], noise = k->noise_a * (m[i] > 0 ? m[i] : 0) + k->noise_b;
		const float keep = var > noise ? (var - noise) / var : 0;

		v[i] = m[i] + (v[i] - m[i]) * keep * p->sharp;
	}
	/* the matrix's rows sum to one: each colour is green and so much of the two differences */
	const float (*M)[3] = isp->ccm;
	const uint8_t *g8 = isp->gamma;
	const uint32_t full = k->mcus * 16;
	const int off = (int)(first - from);

	const int wide = (int)k->w;

	for (uint32_t y = 0; y < rows; y++) {
		const int sy = off + (int)(p->turned ? rows - 1 - y : y);
		const float *t = v + (size_t)sy * w, *r = dr + (size_t)(sy / P) * gw, *b = db + (size_t)(sy / P) * gw;
		uint8_t *o = yy + (size_t)y * full;
		int ia[WIDE], ic[WIDE], id[WIDE];

		for (int i = 0; i < gw; i++) {
			const float kr = M[0][0] * r[i] + M[0][2] * b[i], kg = M[1][0] * r[i] + M[1][2] * b[i], kb = M[2][0] * r[i] + M[2][2] * b[i];

			for (int j = 0; j < P; j++) {
				const float g = t[i * P + j];

				ia[i * P + j] = (int)(g + kr);
				ic[i * P + j] = (int)(g + kg);
				id[i * P + j] = (int)(g + kb);
			}
		}
		for (int x = 0; x < w; x++) {
			ia[x] = ia[x] < 0 ? 0 : ia[x] > 4095 ? 4095 : ia[x];
			ic[x] = ic[x] < 0 ? 0 : ic[x] > 4095 ? 4095 : ic[x];
			id[x] = id[x] < 0 ? 0 : id[x] > 4095 ? 4095 : id[x];
		}
		for (int x = lm; x < lm + mine; x++) {
			const int at = (int)left + x - lm;
			const uint32_t l = 19595u * g8[ia[x]] + 38470u * g8[ic[x]] + 7471u * g8[id[x]];

			o[p->turned ? wide - 1 - at : at] = (uint8_t)((l + 32768) >> 16);
		}
	}
	for (uint32_t y = 0; y < rows / 2; y++) {
		const int sy = off + (int)(p->turned ? rows - 2 - 2 * y : 2 * y);
		const float *t = v + (size_t)sy * w, *r = dr + (size_t)(sy / P) * gw, *b = db + (size_t)(sy / P) * gw;
		uint8_t *cb = cc[0] + (size_t)y * full / 2, *cr = cc[1] + (size_t)y * full / 2;

		for (int x = lm / 2; x < (lm + mine) / 2; x++) {
			const int i = 2 * x / P, put = (int)left / 2 + x - lm / 2, at = p->turned ? wide / 2 - 1 - put : put;
			const float g = (t[2 * x] + t[2 * x + 1] + t[2 * x + w] + t[2 * x + 1 + w]) * 0.25f;
			const int a = (int)(g + M[0][0] * r[i] + M[0][2] * b[i]), c = (int)(g + M[1][0] * r[i] + M[1][2] * b[i]);
			const int d = (int)(g + M[2][0] * r[i] + M[2][2] * b[i]);
			const int R = g8[a < 0 ? 0 : a > 4095 ? 4095 : a], G = g8[c < 0 ? 0 : c > 4095 ? 4095 : c], B = g8[d < 0 ? 0 : d > 4095 ? 4095 : d];
			const int u = (-11059 * R - 21709 * G + 32768 * B + (128 << 16) + 32767) >> 16;
			const int z = (32768 * R - 27439 * G - 5329 * B + (128 << 16) + 32767) >> 16;

			cb[at] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
			cr[at] = (uint8_t)(z < 0 ? 0 : z > 255 ? 255 : z);
		}
	}
}

static void *
hand(void *context)
{
	struct work *k = context;
	const uint32_t full = k->mcus * 16;
	float *mem = malloc(((size_t)WIDE * ROWS * 5 + 8 * WIDE) * sizeof(float));
	uint8_t *raw = malloc((size_t)k->p->frame.stride * ROWS), *y = malloc((size_t)full * STRIP * 3 / 2);
	uint8_t *cc[2] = { y + (size_t)full * STRIP, y + (size_t)full * STRIP * 5 / 4 };

	for (;;) {
		const uint32_t s = __atomic_fetch_add(&k->next, 1, __ATOMIC_RELAXED);

		if (s >= k->strips || k->failed) {
			break;
		}
		if (mem == NULL || raw == NULL || y == NULL || !strip(k, s * STRIP, mem, raw, y, cc)) {
			k->failed = true;
			break;
		}
		struct bytes *out = &k->out[s];

		for (uint32_t r = 0; r < STRIP / 16 && s * STRIP + r * 16 < k->h; r++) {
			struct bits b = { out, 0, 0 };
			int dc[3] = { 0, 0, 0 };

			for (uint32_t m = 0; m < k->mcus; m++) {
				if ((m & 63) == 0 && !room(out, 64 * 6 * 64 * 4)) {
					k->failed = true;
					goto done;
				}
				const uint8_t *at = y + (size_t)r * 16 * full + m * 16;

				for (int i = 0; i < 4; i++) {
					block(&b, at + (size_t)(i >> 1) * 8 * full + (i & 1) * 8, full, k->divide[0], &dc[0], &k->dc[0], &k->ac[0]);
				}
				for (int i = 0; i < 2; i++) {
					block(&b, cc[i] + (size_t)r * 8 * (full / 2) + m * 8, full / 2, k->divide[1], &dc[1 + i], &k->dc[1], &k->ac[1]);
				}
			}
			put(&b, 0x7f, 7);               /* (ones to the byte's end) */
			const uint32_t row = s * (STRIP / 16) + r;

			if (room(out, 2) && (row + 1) * 16 < k->h) {
				out->p[out->n++] = 0xff;
				out->p[out->n++] = (uint8_t)(0xd0 + (row & 7));
			}
		}
	}
done:
	free(mem);
	free(raw);
	free(y);
	return NULL;
}

static void
segment(struct bytes *b, uint8_t marker, const uint8_t *p, size_t n)
{
	const uint8_t h[4] = { 0xff, marker, (uint8_t)((n + 2) >> 8), (uint8_t)(n + 2) };

	if (room(b, n + 4)) {
		memcpy(b->p + b->n, h, 4);
		memcpy(b->p + b->n + 4, p, n);
		b->n += n + 4;
	}
}

static void
table(struct bytes *b, uint8_t id, const uint8_t n[16], const uint8_t *v)
{
	uint8_t t[17 + 256];
	size_t c = 0;

	t[0] = id;
	memcpy(t + 1, n, 16);
	for (int i = 0; i < 16; i++) {
		c += n[i];
	}
	memcpy(t + 17, v, c);
	segment(b, 0xc4, t, 17 + c);
}

/* an Exif segment's pixel dimensions, and its thumbnail's left alone: the numbers of the picture it is now with */
static void
exif_size(uint8_t *p, size_t n, uint32_t w, uint32_t h)
{
	if (n < 14 || memcmp(p, "Exif\0\0", 6) != 0) {
		return;
	}
	uint8_t *t = p + 6;
	const size_t most = n - 6;
	const bool big = t[0] == 'M';
#define U16(o) (big ? (uint32_t)(t[o] << 8 | t[(o) + 1]) : (uint32_t)(t[(o) + 1] << 8 | t[o]))
#define U32(o) (big ? U16(o) << 16 | U16((o) + 2) : U16((o) + 2) << 16 | U16(o))
	uint32_t at = U32(4);

	for (int level = 0; level < 2; level++) {
		uint32_t next = 0;

		if ((size_t)at + 2 > most) {
			return;
		}
		const uint32_t count = U16(at);

		for (uint32_t i = 0; i < count && (size_t)at + 2 + 12 * (i + 1) <= most; i++) {
			const uint32_t e = at + 2 + 12 * i, tag = U16(e);

			if (tag == 0x8769) {
				next = U32(e + 8);
			} else if (tag == 0xa002 || tag == 0xa003 || tag == 0x100 || tag == 0x101) {
				const uint32_t v = tag == 0xa002 || tag == 0x100 ? w : h;

				t[e + 2] = big ? 0 : 4;                 /* a LONG */
				t[e + 3] = big ? 4 : 0;
				for (int j = 0; j < 4; j++) {
					t[e + 8 + j] = (uint8_t)(v >> (big ? 24 - 8 * j : 8 * j));
				}
			}
		}
		if (next == 0) {
			return;
		}
		at = next;
	}
#undef U16
#undef U32
}

/* the size a JPEG file says it has */
bool
full_jpeg_size(const uint8_t *p, size_t n, uint32_t *w, uint32_t *h)
{
	for (size_t at = 2; n > 4 && p[0] == 0xff && p[1] == 0xd8 && at + 9 < n && p[at] == 0xff;) {
		const uint8_t m = p[at + 1];

		if (m >= 0xc0 && m <= 0xc2) {
			*h = (uint32_t)(p[at + 5] << 8 | p[at + 6]);
			*w = (uint32_t)(p[at + 7] << 8 | p[at + 8]);
			return *w != 0 && *h != 0;
		}
		at += 2 + (size_t)(p[at + 2] << 8 | p[at + 3]);
	}
	return false;
}

uint8_t *
full_jpeg(const struct full_picture *p, const uint8_t *like, size_t like_bytes, size_t *bytes, uint32_t *width, uint32_t *height)
{
	static const float scale[8] = { 1.0f, 1.387039845f, 1.306562965f, 1.175875602f, 1.0f, 0.785694958f, 0.541196100f, 0.275899379f };
	const struct darwin_camera_frame *f = &p->frame;
	struct work k = { .p = p, .quad = p->quad ? 2 : 1 };
	struct bytes head = { 0 };
	uint32_t lw = 4, lh = 3;
	uint8_t q[2][64];
	pthread_t t[8];
	pthread_attr_t attr;
	int threads = 0;

	/* the middle of the frame, in the proportions of the photograph it takes the place of, and as far in as the zoom */
	if (like != NULL) {
		(void)full_jpeg_size(like, like_bytes, &lw, &lh);
	}
	double w = f->width / (p->zoom > 1 ? p->zoom : 1), h = f->height / (p->zoom > 1 ? p->zoom : 1);

	if (w * lh > h * lw) {
		w = h * lw / lh;
	} else {
		h = w * lh / lw;
	}
	/* (a camera's 4:3 is 4000x3000 or 4656x3496: near enough is the whole of it) */
	k.w = f->width - w < 40 ? f->width : (uint32_t)w / 16 * 16;
	k.h = f->height - h < 40 ? f->height : (uint32_t)h / 8 * 8;
	k.x0 = (f->width - k.w) / 2 / 4 * 4;
	k.y0 = (f->height - k.h) / 2 / 4 * 4;
	k.mcus = (k.w + 15) / 16;
	k.strips = (k.h + STRIP - 1) / STRIP;
	/*
	 * The noise: a pixel's variance is its level times the gain and a little more (measured on frames of this phone, in
	 * 10-bit steps), and the working scale is 4 * digital * the colours' gains over them.
	 */
	const float gain = f->gain_unity ? (float)f->gain / (float)f->gain_unity : 1;
	const float to = 4 * p->isp->digital * (isp_mid_gain(p->isp));

	k.noise_a = p->noise_a * gain * to * p->denoise;
	k.noise_b = p->noise_b * gain * gain * to * to * p->denoise;
	k.radius = gain * p->isp->digital < 3 ? 1 : gain * p->isp->digital < 12 ? 2 : gain * p->isp->digital < 48 ? 3 : 4;
	make_code(&k.dc[0], dc_y_n, dc_v);
	make_code(&k.dc[1], dc_c_n, dc_v);
	make_code(&k.ac[0], ac_y_n, ac_y_v);
	make_code(&k.ac[1], ac_c_n, ac_c_v);
	for (int c = 0; c < 2; c++) {
		const int s = p->quality < 50 ? 5000 / p->quality : 200 - 2 * p->quality;

		for (int i = 0; i < 64; i++) {
			const int v = ((c ? quant_c : quant_y)[i] * s + 50) / 100;

			q[c][i] = (uint8_t)(v < 1 ? 1 : v > 255 ? 255 : v);
			/* (the transform leaves its rows and columns as they were: turned twice) */
			k.divide[c][i] = 1.0f / ((float)q[c][i] * scale[i >> 3] * scale[i & 7] * 8);
		}
	}
	if ((k.out = calloc(k.strips, sizeof(*k.out))) == NULL) {
		return NULL;
	}
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 1 << 20);
#ifdef __APPLE__
	pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INITIATED, 0);
#endif
	for (int i = 0; i < p->threads && i < 8; i++) {
		threads += pthread_create(&t[threads], &attr, hand, &k) == 0;
	}
	if (threads == 0) {
		hand(&k);
	}
	for (int i = 0; i < threads; i++) {
		pthread_join(t[i], NULL);
	}

	/* the file: what the photograph had before its picture (Exif, the colour space), then ours */
	size_t all = 0;
	uint8_t *done = NULL;

	if (room(&head, 4096)) {
		head.p[head.n++] = 0xff;
		head.p[head.n++] = 0xd8;
	}
	for (size_t at = 2; like != NULL && at + 4 < like_bytes && like[at] == 0xff && like[at + 1] >= 0xe0 && like[at + 1] <= 0xef;) {
		const size_t n = (size_t)(like[at + 2] << 8 | like[at + 3]);

		if (n < 2 || at + 2 + n > like_bytes) {
			break;
		}
		if (!(like[at + 1] == 0xe2 && n > 6 && memcmp(like + at + 4, "MPF", 4) == 0)) { /* (other pictures' places in the file) */
			const size_t was = head.n + 4;

			segment(&head, like[at + 1], like + at + 4, n - 2);
			if (!head.failed && like[at + 1] == 0xe1) {
				exif_size(head.p + was, n - 2, k.w, k.h);
			}
		}
		at += 2 + n;
	}
	for (int c = 0; c < 2; c++) {
		uint8_t s[65];

		s[0] = (uint8_t)c;
		for (int i = 0; i < 64; i++) {
			s[1 + i] = q[c][zigzag[i]];
		}
		segment(&head, 0xdb, s, 65);
	}
	const uint8_t sof[15] = { 8, (uint8_t)(k.h >> 8), (uint8_t)k.h, (uint8_t)(k.w >> 8), (uint8_t)k.w, 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1 };
	const uint8_t dri[2] = { (uint8_t)(k.mcus >> 8), (uint8_t)k.mcus }, sos[10] = { 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0 };

	segment(&head, 0xc0, sof, 15);
	table(&head, 0x00, dc_y_n, dc_v);
	table(&head, 0x10, ac_y_n, ac_y_v);
	table(&head, 0x01, dc_c_n, dc_v);
	table(&head, 0x11, ac_c_n, ac_c_v);
	segment(&head, 0xdd, dri, 2);
	segment(&head, 0xda, sos, 10);
	all = head.n + 2;
	for (uint32_t s = 0; s < k.strips; s++) {
		k.failed |= k.out[s].failed;
		all += k.out[s].n;
	}
	if (!k.failed && !head.failed && (done = malloc(all)) != NULL) {
		size_t at = head.n;

		memcpy(done, head.p, head.n);
		for (uint32_t s = 0; s < k.strips; s++) {
			memcpy(done + at, k.out[s].p, k.out[s].n);
			at += k.out[s].n;
			free(k.out[s].p);
			k.out[s].p = NULL;
		}
		done[at++] = 0xff;
		done[at++] = 0xd9;
		*bytes = at;
		*width = k.w;
		*height = k.h;
	}
	for (uint32_t s = 0; s < k.strips; s++) {
		free(k.out[s].p);
	}
	free(k.out);
	free(head.p);
	return done;
}
