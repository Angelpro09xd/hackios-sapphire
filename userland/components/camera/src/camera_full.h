/* A photograph of every pixel of the sensor, as a JPEG file (camera_full.c) */
#ifndef CAMERA_FULL_H
#define CAMERA_FULL_H

#include "camera_isp.h"

struct full_picture {
	struct darwin_camera_frame frame;       /* the whole frame's header; its stride is the memory's */
	/* N of the frame's bytes from AT (from the header's end); called by several threads */
	bool            (*read)(void *context, uint64_t at, uint8_t *to, size_t n);
	void *          context;
	const struct isp *isp;                  /* the preview's, its digital gain what this frame needs */
	bool            quad;                   /* each colour of the pattern is 2x2 pixels */
	bool            turned;                 /* half round */
	float           zoom;                   /* the middle 1/zoom of it each way */
	float           noise_a, noise_b;       /* a pixel's variance over (gain * level), and over gain squared */
	float           denoise;                /* how much of it is taken for noise (1: as measured) */
	float           sharp;                  /* 1: as it is */
	int             quality, threads;
};

/*
 * The file (malloc()'s), NULL if it cannot be made. LIKE: the photograph iOS made of the same scene, whose proportions, Exif and colour
 * space it takes (may be NULL).
 */
uint8_t *full_jpeg(const struct full_picture *p, const uint8_t *like, size_t like_bytes, size_t *bytes, uint32_t *width, uint32_t *height);
bool full_jpeg_size(const uint8_t *p, size_t n, uint32_t *w, uint32_t *h);

static inline float
isp_mid_gain(const struct isp *isp)
{
	return (isp->wb[0] + 2 * isp->wb[1] + isp->wb[2]) / 4;
}

#endif
