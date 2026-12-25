// SPDX-License-Identifier: GPL-2.0-only
/*
 * libq100isp.c - Fast V4L2 MMAP + MTK ISP6s 40-bit LE RAW10 software ISP
 *                for UNIWA Q100 (IMX298 rear + GC08A8 front).
 *
 * Provides:
 *   - Strict V4L2 capture on /dev/video0 using V4L2_PIX_FMT_MTISP_SRGGB10 ('MBRA')
 *   - Buffer integrity checks (index, V4L2_BUF_FLAG_ERROR, bytesused, stride, QBUF errors)
 *   - step == 0: True full-resolution bilinear Bayer debayer (2328x1748 / 3264x2448)
 *   - step == 1: Half-resolution 2x2 block debayer (1164x874 / 1632x1224)
 *   - step >= 2: Fast subsampled live viewfinder debayer (~5 ms/frame on Cortex-A76)
 *   - Highlight-safe Gray-World AWB + sRGB gamma 2.2 + 90/180/270 rotation & mirror
 *   - Fast Tenengrad focus sharpness metric for Contrast-Detection Auto-Focus (CDAF)
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

#ifndef V4L2_PIX_FMT_MTISP_SRGGB10
#define V4L2_PIX_FMT_MTISP_SRGGB10 v4l2_fourcc('M', 'B', 'R', 'A')
#endif

#define NUM_BUFS 4

struct v4l_buf {
	void *start;
	size_t length;
};

struct q100_cam_ctx {
	int fd;
	uint32_t width;
	uint32_t height;
	uint32_t bpl;
	uint32_t sizeimage;
	uint32_t nbufs;
	struct v4l_buf bufs[NUM_BUFS];
	int streaming;
	uint8_t gamma_lut[1024];
	/* Smoothed AWB gains (relative to G=1.0) */
	float kr;
	float kb;
	int awb_init;
};

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do {
		r = ioctl(fd, req, arg);
	} while (r == -1 && errno == EINTR);
	return r;
}

void q100_isp_init_gamma_lut(uint8_t lut[1024])
{
	for (int i = 0; i < 1024; i++) {
		double x = (double)i / 1023.0;
		double y = (x <= 0.0031308) ? (12.92 * x)
					    : (1.055 * pow(x, 1.0 / 2.2) - 0.055);
		int v = (int)(y * 255.0 + 0.5);
		if (v < 0) v = 0;
		if (v > 255) v = 255;
		lut[i] = (uint8_t)v;
	}
}

struct q100_cam_ctx *q100_cam_open(const char *dev, uint32_t width, uint32_t height)
{
	struct q100_cam_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->fd = open(dev, O_RDWR | O_NONBLOCK);
	if (ctx->fd < 0) {
		free(ctx);
		return NULL;
	}
	q100_isp_init_gamma_lut(ctx->gamma_lut);
	ctx->kr = 1.6f;
	ctx->kb = 1.4f;

	struct v4l2_format fmt;
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = width;
	fmt.fmt.pix.height = height;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MTISP_SRGGB10;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (xioctl(ctx->fd, VIDIOC_S_FMT, &fmt) < 0)
		goto err;

	/* Verify V4L2 format contract strictly */
	if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_MTISP_SRGGB10)
		goto err;
	if (fmt.fmt.pix.width < 64 || fmt.fmt.pix.height < 64 ||
	    (fmt.fmt.pix.width & 3U) != 0 || (fmt.fmt.pix.height & 1U) != 0)
		goto err;
	uint32_t min_bpl = (fmt.fmt.pix.width / 4U) * 5U;
	if (fmt.fmt.pix.bytesperline < min_bpl)
		goto err;
	uint64_t expected_sz = (uint64_t)fmt.fmt.pix.bytesperline * fmt.fmt.pix.height;
	if (expected_sz == 0 || fmt.fmt.pix.sizeimage < expected_sz)
		goto err;

	ctx->width = fmt.fmt.pix.width;
	ctx->height = fmt.fmt.pix.height;
	ctx->bpl = fmt.fmt.pix.bytesperline;
	ctx->sizeimage = fmt.fmt.pix.sizeimage;

	struct v4l2_requestbuffers req;
	memset(&req, 0, sizeof(req));
	req.count = NUM_BUFS;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	if (xioctl(ctx->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2)
		goto err;
	if (req.count > NUM_BUFS)
		req.count = NUM_BUFS;
	ctx->nbufs = req.count;

	for (uint32_t i = 0; i < ctx->nbufs; i++) {
		struct v4l2_buffer buf;
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		if (xioctl(ctx->fd, VIDIOC_QUERYBUF, &buf) < 0)
			goto err_unmap;
		if ((uint64_t)buf.length < expected_sz)
			goto err_unmap;
		ctx->bufs[i].length = buf.length;
		ctx->bufs[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
					  MAP_SHARED, ctx->fd, buf.m.offset);
		if (ctx->bufs[i].start == MAP_FAILED) {
			ctx->bufs[i].start = NULL;
			goto err_unmap;
		}
		if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0)
			goto err_unmap;
	}

	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (xioctl(ctx->fd, VIDIOC_STREAMON, &type) < 0)
		goto err_unmap;
	ctx->streaming = 1;
	return ctx;

err_unmap:
	for (uint32_t i = 0; i < NUM_BUFS; i++) {
		if (ctx->bufs[i].start)
			munmap(ctx->bufs[i].start, ctx->bufs[i].length);
	}
err:
	close(ctx->fd);
	free(ctx);
	return NULL;
}

int q100_cam_get_size(const struct q100_cam_ctx *ctx, uint32_t *w, uint32_t *h)
{
	if (!ctx)
		return -EINVAL;
	if (w) *w = ctx->width;
	if (h) *h = ctx->height;
	return 0;
}

void q100_cam_close(struct q100_cam_ctx *ctx)
{
	if (!ctx)
		return;
	if (ctx->streaming) {
		enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		xioctl(ctx->fd, VIDIOC_STREAMOFF, &type);
	}
	for (uint32_t i = 0; i < NUM_BUFS; i++) {
		if (ctx->bufs[i].start)
			munmap(ctx->bufs[i].start, ctx->bufs[i].length);
	}
	close(ctx->fd);
	free(ctx);
}

/* Unpack 4 pixels at x_group (4-pixel aligned) from MTK 40-bit LE RAW10 row */
static inline void unpack4(const uint8_t *row, uint32_t g, uint16_t out[4])
{
	const uint8_t *p = row + (size_t)g * 5;
	uint32_t b0 = p[0], b1 = p[1], b2 = p[2], b3 = p[3], b4 = p[4];
	out[0] = (uint16_t)( b0        | ((b1 & 0x03U) << 8));
	out[1] = (uint16_t)((b1 >> 2)  | ((b2 & 0x0fU) << 6));
	out[2] = (uint16_t)((b2 >> 4)  | ((b3 & 0x3fU) << 4));
	out[3] = (uint16_t)((b3 >> 6)  | ( b4          << 2));
}

static inline void apply_pixel(int R, int G, int B, float kr, float kb,
			       float scale, const uint8_t lut[1024],
			       uint8_t *dst)
{
	float rf = R * kr * scale;
	float gf = G * scale;
	float bf = B * kb * scale;
	/* Preserve neutral white on sensor-saturated highlights */
	int mx = R > G ? (R > B ? R : B) : (G > B ? G : B);
	if (mx >= 930) {
		float w = mx * scale;
		if (rf < w) rf = w;
		if (gf < w) gf = w;
		if (bf < w) bf = w;
	}
	int ri = (int)rf; if (ri < 0) ri = 0; else if (ri > 1023) ri = 1023;
	int gi = (int)gf; if (gi < 0) gi = 0; else if (gi > 1023) gi = 1023;
	int bi = (int)bf; if (bi < 0) bi = 0; else if (bi > 1023) bi = 1023;
	dst[0] = lut[ri];
	dst[1] = lut[gi];
	dst[2] = lut[bi];
}

static void rotate_rgb(const uint8_t *src, uint32_t sw, uint32_t sh,
		       uint8_t *dst, int rot_deg, int mirror_h)
{
	uint32_t dw = (rot_deg == 90 || rot_deg == 270) ? sh : sw;

	for (uint32_t y = 0; y < sh; y++) {
		const uint8_t *srow = src + (size_t)y * sw * 3;
		for (uint32_t x = 0; x < sw; x++) {
			uint32_t dx, dy;
			if (rot_deg == 90) {
				dx = sh - 1 - y;
				dy = x;
			} else if (rot_deg == 180) {
				dx = sw - 1 - x;
				dy = sh - 1 - y;
			} else if (rot_deg == 270) {
				dx = y;
				dy = sw - 1 - x;
			} else {
				dx = x;
				dy = y;
			}
			if (mirror_h)
				dx = dw - 1 - dx;
			uint8_t *d = dst + ((size_t)dy * dw + dx) * 3;
			const uint8_t *s = srow + (size_t)x * 3;
			d[0] = s[0];
			d[1] = s[1];
			d[2] = s[2];
		}
	}
}

/*
 * Pure MTK 40-bit LE RAW10 -> RGB24 decoder (used by both live V4L2 capture
 * and host-side regression tests).
 *
 *   step == 0 -> TRUE full-resolution bilinear Bayer debayer (width x height)
 *   step == 1 -> crisp half-resolution 2x2 debayer (width/2 x height/2)
 *   step >= 2 -> ultra-fast subsampled viewfinder (width/(2*step) x height/(2*step))
 */
int q100_isp_decode_raw10p(const uint8_t *raw, size_t raw_len,
			   uint32_t width, uint32_t height, uint32_t bpl,
			   uint8_t *out_rgb, size_t out_cap,
			   int step, int rot_deg, int mirror_h,
			   float *kr_io, float *kb_io, int *awb_init_io,
			   const uint8_t gamma_lut[1024],
			   float *out_mean_luma, uint32_t *out_w, uint32_t *out_h)
{
	if (!raw || !out_rgb || !gamma_lut || step < 0)
		return -EINVAL;
	if (rot_deg != 0 && rot_deg != 90 && rot_deg != 180 && rot_deg != 270)
		return -EINVAL;
	if (width < 8 || height < 4 || (width & 3U) != 0 || (height & 1U) != 0)
		return -EINVAL;
	uint32_t min_bpl = (width / 4U) * 5U;
	if (bpl < min_bpl)
		return -EINVAL;
	size_t req_raw = (size_t)bpl * (size_t)height;
	if (raw_len < req_raw)
		return -EINVAL;

	uint32_t sw, sh;
	if (step == 0) {
		sw = width;
		sh = height;
	} else {
		sw = (width / 2U) / (uint32_t)step;
		sh = (height / 2U) / (uint32_t)step;
	}
	if (sw == 0 || sh == 0)
		return -EINVAL;

	size_t out_sz = (size_t)sw * (size_t)sh * 3U;
	if (out_cap < out_sz)
		return -ENOSPC;

	/* Pass 1: quick AWB + luma statistics on sparse grid */
	double r_sum = 1.0, g_sum = 1.0, b_sum = 1.0, luma_sum = 0.0;
	uint32_t luma_cnt = 0;
	const int bl = 64;
	uint32_t y_stride_stat = (height / 2U) / 32U;
	if (y_stride_stat < 2) y_stride_stat = 2;
	uint32_t x_groups = width / 4U;

	for (uint32_t by = 0; by < height / 2U; by += y_stride_stat) {
		const uint8_t *r0 = raw + (size_t)(by * 2U) * bpl;
		const uint8_t *r1 = r0 + bpl;
		for (uint32_t g = 0; g < x_groups; g += 8) {
			uint16_t a[4], b[4];
			unpack4(r0, g, a);
			unpack4(r1, g, b);
			int R = (int)a[0] - bl; if (R < 0) R = 0;
			int G = (((int)a[1] + (int)b[0]) >> 1) - bl; if (G < 0) G = 0;
			int B = (int)b[1] - bl; if (B < 0) B = 0;
			luma_sum += G;
			luma_cnt++;
			if (R < 880 && G < 880 && B < 880 && G > 16) {
				r_sum += R;
				g_sum += G;
				b_sum += B;
			}
		}
	}

	float t_kr = (float)(g_sum / r_sum);
	float t_kb = (float)(g_sum / b_sum);
	if (t_kr < 1.0f) t_kr = 1.0f; else if (t_kr > 2.4f) t_kr = 2.4f;
	if (t_kb < 1.0f) t_kb = 1.0f; else if (t_kb > 2.4f) t_kb = 2.4f;

	float kr = kr_io ? *kr_io : 1.6f;
	float kb = kb_io ? *kb_io : 1.4f;
	if (!awb_init_io || !(*awb_init_io)) {
		kr = t_kr;
		kb = t_kb;
		if (awb_init_io) *awb_init_io = 1;
	} else {
		kr = kr * 0.85f + t_kr * 0.15f;
		kb = kb * 0.85f + t_kb * 0.15f;
	}
	if (kr_io) *kr_io = kr;
	if (kb_io) *kb_io = kb;

	float mean_luma = (luma_cnt > 0) ? (float)(luma_sum / luma_cnt) : 0.0f;
	if (out_mean_luma)
		*out_mean_luma = mean_luma;

	float scale = 1.07f;
	if (mean_luma > 2.0f && mean_luma < 90.0f) {
		scale = 115.0f / mean_luma;
		if (scale > 2.8f) scale = 2.8f;
	}

	uint8_t *tmp = (rot_deg == 0 && !mirror_h) ? out_rgb : malloc(out_sz);
	if (!tmp)
		return -ENOMEM;

	if (step == 0) {
		/* True full-resolution bilinear Bayer debayer (RGGB) */
		uint16_t *plane = malloc((size_t)width * (size_t)height * sizeof(uint16_t));
		if (!plane) {
			if (tmp != out_rgb)
				free(tmp);
			return -ENOMEM;
		}
		for (uint32_t y = 0; y < height; y++) {
			const uint8_t *r = raw + (size_t)y * bpl;
			uint16_t *dst_row = plane + (size_t)y * width;
			for (uint32_t g = 0; g < x_groups; g++) {
				uint16_t p[4];
				unpack4(r, g, p);
				for (int k = 0; k < 4; k++) {
					int v = (int)p[k] - bl;
					dst_row[g * 4U + (uint32_t)k] = (uint16_t)(v > 0 ? v : 0);
				}
			}
		}

		for (uint32_t y = 0; y < height; y++) {
			uint32_t ym1 = (y > 0) ? (y - 1U) : 0;
			uint32_t yp1 = (y + 1U < height) ? (y + 1U) : (height - 1U);
			const uint16_t *ru = plane + (size_t)ym1 * width;
			const uint16_t *rc = plane + (size_t)y * width;
			const uint16_t *rd = plane + (size_t)yp1 * width;
			uint8_t *drow = tmp + (size_t)y * width * 3U;

			if ((y & 1U) == 0) {
				/* Even row: R, Gr, R, Gr, ... */
				for (uint32_t x = 0; x < width; x++) {
					uint32_t xm1 = (x > 0) ? (x - 1U) : 0;
					uint32_t xp1 = (x + 1U < width) ? (x + 1U) : (width - 1U);
					int R, G, B;
					if ((x & 1U) == 0) {
						/* R site */
						R = rc[x];
						G = ((int)rc[xm1] + (int)rc[xp1] + (int)ru[x] + (int)rd[x]) >> 2;
						B = ((int)ru[xm1] + (int)ru[xp1] + (int)rd[xm1] + (int)rd[xp1]) >> 2;
					} else {
						/* Gr site */
						G = rc[x];
						R = ((int)rc[xm1] + (int)rc[xp1]) >> 1;
						B = ((int)ru[x] + (int)rd[x]) >> 1;
					}
					apply_pixel(R, G, B, kr, kb, scale, gamma_lut, drow + (size_t)x * 3U);
				}
			} else {
				/* Odd row: Gb, B, Gb, B, ... */
				for (uint32_t x = 0; x < width; x++) {
					uint32_t xm1 = (x > 0) ? (x - 1U) : 0;
					uint32_t xp1 = (x + 1U < width) ? (x + 1U) : (width - 1U);
					int R, G, B;
					if ((x & 1U) == 0) {
						/* Gb site */
						G = rc[x];
						R = ((int)ru[x] + (int)rd[x]) >> 1;
						B = ((int)rc[xm1] + (int)rc[xp1]) >> 1;
					} else {
						/* B site */
						B = rc[x];
						G = ((int)rc[xm1] + (int)rc[xp1] + (int)ru[x] + (int)rd[x]) >> 2;
						R = ((int)ru[xm1] + (int)ru[xp1] + (int)rd[xm1] + (int)rd[xp1]) >> 2;
					}
					apply_pixel(R, G, B, kr, kb, scale, gamma_lut, drow + (size_t)x * 3U);
				}
			}
		}
		free(plane);
	} else {
		/* Fast 2x2 block or subsampled viewfinder debayer */
		for (uint32_t oy = 0; oy < sh; oy++) {
			uint32_t sy = oy * (uint32_t)step * 2U;
			const uint8_t *r0 = raw + (size_t)sy * bpl;
			const uint8_t *r1 = r0 + bpl;
			uint8_t *drow = tmp + (size_t)oy * sw * 3U;

			if (step == 1) {
				for (uint32_t g = 0; g < sw / 2U; g++) {
					uint16_t a[4], b[4];
					unpack4(r0, g, a);
					unpack4(r1, g, b);
					int R0 = (int)a[0] - bl; if (R0 < 0) R0 = 0;
					int G0 = (((int)a[1] + (int)b[0]) >> 1) - bl; if (G0 < 0) G0 = 0;
					int B0 = (int)b[1] - bl; if (B0 < 0) B0 = 0;
					apply_pixel(R0, G0, B0, kr, kb, scale,
						    gamma_lut, drow + (size_t)(g * 2U) * 3U);

					int R1 = (int)a[2] - bl; if (R1 < 0) R1 = 0;
					int G1 = (((int)a[3] + (int)b[2]) >> 1) - bl; if (G1 < 0) G1 = 0;
					int B1 = (int)b[3] - bl; if (B1 < 0) B1 = 0;
					apply_pixel(R1, G1, B1, kr, kb, scale,
						    gamma_lut, drow + (size_t)(g * 2U + 1U) * 3U);
				}
			} else {
				for (uint32_t ox = 0; ox < sw; ox++) {
					uint32_t sx = ox * (uint32_t)step * 2U;
					uint32_t g = sx >> 2;
					uint32_t sub = sx & 2U;
					uint16_t a[4], b[4];
					unpack4(r0, g, a);
					unpack4(r1, g, b);
					int R = (int)a[sub] - bl; if (R < 0) R = 0;
					int G = (((int)a[sub + 1U] + (int)b[sub]) >> 1) - bl; if (G < 0) G = 0;
					int B = (int)b[sub + 1U] - bl; if (B < 0) B = 0;
					apply_pixel(R, G, B, kr, kb, scale,
						    gamma_lut, drow + (size_t)ox * 3U);
				}
			}
		}
	}

	if (tmp != out_rgb) {
		rotate_rgb(tmp, sw, sh, out_rgb, rot_deg, mirror_h);
		free(tmp);
	}
	if (out_w) *out_w = (rot_deg == 90 || rot_deg == 270) ? sh : sw;
	if (out_h) *out_h = (rot_deg == 90 || rot_deg == 270) ? sw : sh;
	return 0;
}

/*
 * Grab one validated frame from /dev/video0 and debayer into RGB24.
 *   out_cap : capacity of out_rgb in bytes (returns -ENOSPC if too small)
 *   step = 0 -> full-res bilinear (width x height)
 *   step = 1 -> half-res (width/2 x height/2)
 *   step = 2 -> quarter-res live viewfinder (width/4 x height/4)
 *
 * Rejects V4L2_BUF_FLAG_ERROR or truncated bytesused frames (re-queues and
 * returns -EIO) and propagates VIDIOC_QBUF failures cleanly.
 */
int q100_cam_grab_rgb(struct q100_cam_ctx *ctx, uint8_t *out_rgb, size_t out_cap,
		      int step, int rot_deg, int mirror_h,
		      float *out_mean_luma, uint32_t *out_w, uint32_t *out_h)
{
	if (!ctx || !ctx->streaming || !out_rgb || step < 0)
		return -EINVAL;

	fd_set fds;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	FD_ZERO(&fds);
	FD_SET(ctx->fd, &fds);
	int r = select(ctx->fd + 1, &fds, NULL, NULL, &tv);
	if (r <= 0)
		return (r == 0) ? -ETIMEDOUT : -errno;

	struct v4l2_buffer buf;
	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	if (xioctl(ctx->fd, VIDIOC_DQBUF, &buf) < 0)
		return -errno;

	if (buf.index >= ctx->nbufs || !ctx->bufs[buf.index].start)
		return -EIO;

	size_t expected = (size_t)ctx->bpl * (size_t)ctx->height;
	size_t buf_len = ctx->bufs[buf.index].length;
	int bad_frame = (buf.flags & V4L2_BUF_FLAG_ERROR) ||
			(buf.bytesused < expected) ||
			(buf.bytesused > buf_len);

	int dec_rc;
	if (bad_frame) {
		dec_rc = -EIO;
	} else {
		dec_rc = q100_isp_decode_raw10p(
			(const uint8_t *)ctx->bufs[buf.index].start,
			buf.bytesused,
			ctx->width, ctx->height, ctx->bpl,
			out_rgb, out_cap,
			step, rot_deg, mirror_h,
			&ctx->kr, &ctx->kb, &ctx->awb_init,
			ctx->gamma_lut,
			out_mean_luma, out_w, out_h);
	}

	/* Always attempt to re-queue buffer and propagate QBUF failures */
	if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0)
		return -errno;

	return dec_rc;
}

/*
 * Drain all already-completed stale frames from the VB2 queue (non-blocking),
 * then wait for and discard `discard_fresh` newly arriving frames (without
 * debayering). Used after moving the VCM lens so the next grabbed frame is
 * guaranteed to have been exposed 100% AFTER mechanical settling.
 */
int q100_cam_flush(struct q100_cam_ctx *ctx, int discard_fresh)
{
	if (!ctx || !ctx->streaming)
		return -EINVAL;

	/* 1. Non-blocking drain of any already-completed stale buffers */
	for (int guard = 0; guard < NUM_BUFS * 2; guard++) {
		struct v4l2_buffer buf;
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		if (xioctl(ctx->fd, VIDIOC_DQBUF, &buf) < 0) {
			if (errno == EAGAIN)
				break;
			return -errno;
		}
		if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0)
			return -errno;
	}

	/* 2. Discard `discard_fresh` in-flight frames exposed during lens movement */
	for (int i = 0; i < discard_fresh; i++) {
		fd_set fds;
		struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
		FD_ZERO(&fds);
		FD_SET(ctx->fd, &fds);
		int r = select(ctx->fd + 1, &fds, NULL, NULL, &tv);
		if (r <= 0)
			return (r == 0) ? -ETIMEDOUT : -errno;

		struct v4l2_buffer buf;
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		if (xioctl(ctx->fd, VIDIOC_DQBUF, &buf) < 0)
			return -errno;
		if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0)
			return -errno;
	}
	return 0;
}

/*
 * Compute high-frequency Tenengrad focus sharpness DIRECTLY on the 10-bit
 * MTK RAW10P green channel inside the ROI corresponding to screen tap (cx, cy).
 * Zero debayer/gamma/rotation overhead (~0.2 ms on Cortex-A76).
 */
float q100_isp_raw_focus_score(const uint8_t *raw, size_t raw_len,
			       uint32_t width, uint32_t height, uint32_t bpl,
			       float cx, float cy, float frac,
			       int rot_deg, int mirror_h)
{
	if (!raw || width < 32 || height < 32 || (width & 3U) || (height & 1U))
		return -1.0f;
	if (bpl < (width / 4U) * 5U || raw_len < (size_t)bpl * height)
		return -1.0f;

	/* Inverse-map screen (cx, cy) back to raw sensor coordinates (sx, sy) */
	float x1 = mirror_h ? (1.0f - cx) : cx;
	float y1 = cy;
	float sx, sy;
	if (rot_deg == 90) {
		sx = y1;
		sy = 1.0f - x1;
	} else if (rot_deg == 180) {
		sx = 1.0f - x1;
		sy = 1.0f - y1;
	} else if (rot_deg == 270) {
		sx = 1.0f - y1;
		sy = x1;
	} else {
		sx = x1;
		sy = y1;
	}
	if (sx < 0.1f) sx = 0.1f; else if (sx > 0.9f) sx = 0.9f;
	if (sy < 0.1f) sy = 0.1f; else if (sy > 0.9f) sy = 0.9f;
	if (frac < 0.1f) frac = 0.1f; else if (frac > 0.8f) frac = 0.8f;

	/* Operate in 2x2 Bayer cell coordinates: bw = width/2, bh = height/2 */
	int bw = (int)(width / 2U);
	int bh = (int)(height / 2U);
	int hw = (int)(bw * frac * 0.5f);
	int hh = (int)(bh * frac * 0.5f);
	int gx0 = ((int)(bw * sx) - hw) >> 1; /* in 4-px groups (2 Bayer cells/group) */
	int gx1 = ((int)(bw * sx) + hw) >> 1;
	int by0 = (int)(bh * sy) - hh;
	int by1 = (int)(bh * sy) + hh;
	int max_g = (int)(width / 4U) - 2;
	if (gx0 < 1) gx0 = 1;
	if (gx1 > max_g) gx1 = max_g;
	if (by0 < 1) by0 = 1;
	if (by1 > bh - 2) by1 = bh - 2;

	double acc = 0.0;
	uint64_t cnt = 0;
	for (int by = by0; by < by1; by += 2) {
		const uint8_t *r0 = raw + (size_t)(by * 2) * bpl;
		const uint8_t *r1 = r0 + bpl;
		const uint8_t *r2 = r1 + bpl;
		const uint8_t *r3 = r2 + bpl;
		for (int g = gx0; g < gx1; g++) {
			uint16_t a0[4], b0[4], a1[4], b1[4];
			unpack4(r0, (uint32_t)g, a0);
			unpack4(r1, (uint32_t)g, b0);
			unpack4(r2, (uint32_t)g, a1);
			unpack4(r3, (uint32_t)g, b1);
			int g00 = ((int)a0[1] + (int)b0[0]) >> 1;
			int g01 = ((int)a0[3] + (int)b0[2]) >> 1;
			int g10 = ((int)a1[1] + (int)b1[0]) >> 1;
			int dx = g00 - g01;
			int dy = g00 - g10;
			acc += (double)(dx * dx + dy * dy);
			cnt++;
		}
	}
	return cnt ? (float)(acc / (double)cnt) : -1.0f;
}

/*
 * Grab one validated raw frame from /dev/video0 and return its 10-bit green
 * channel focus score directly (zero debayer/rotation/copy overhead).
 */
int q100_cam_grab_focus_raw(struct q100_cam_ctx *ctx,
			    float cx, float cy, float frac,
			    int rot_deg, int mirror_h,
			    float *out_score)
{
	if (!ctx || !ctx->streaming || !out_score)
		return -EINVAL;

	fd_set fds;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	FD_ZERO(&fds);
	FD_SET(ctx->fd, &fds);
	int r = select(ctx->fd + 1, &fds, NULL, NULL, &tv);
	if (r <= 0)
		return (r == 0) ? -ETIMEDOUT : -errno;

	struct v4l2_buffer buf;
	memset(&buf, 0, sizeof(buf));
	buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	buf.memory = V4L2_MEMORY_MMAP;
	if (xioctl(ctx->fd, VIDIOC_DQBUF, &buf) < 0)
		return -errno;

	if (buf.index >= ctx->nbufs || !ctx->bufs[buf.index].start)
		return -EIO;

	size_t expected = (size_t)ctx->bpl * (size_t)ctx->height;
	size_t buf_len = ctx->bufs[buf.index].length;
	int bad_frame = (buf.flags & V4L2_BUF_FLAG_ERROR) ||
			(buf.bytesused < expected) ||
			(buf.bytesused > buf_len);

	int rc = 0;
	if (bad_frame) {
		*out_score = -1.0f;
		rc = -EIO;
	} else {
		float sc = q100_isp_raw_focus_score(
			(const uint8_t *)ctx->bufs[buf.index].start,
			buf.bytesused,
			ctx->width, ctx->height, ctx->bpl,
			cx, cy, frac, rot_deg, mirror_h);
		*out_score = sc;
		if (sc < 0.0f)
			rc = -EIO;
	}

	if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) < 0)
		return -errno;

	return rc;
}

/*
 * Fast 1-pixel Tenengrad focus-sharpness score on green channel in ROI centered
 * at (cx, cy) in [0..1] with size frac * min(w, h). Runs in <0.4 ms on Cortex-A76.
 */
float q100_focus_score(const uint8_t *rgb, uint32_t w, uint32_t h,
		       float cx, float cy, float frac)
{
	if (!rgb || w < 16 || h < 16)
		return -1.0f;
	if (cx < 0.1f) cx = 0.1f; else if (cx > 0.9f) cx = 0.9f;
	if (cy < 0.1f) cy = 0.1f; else if (cy > 0.9f) cy = 0.9f;
	if (frac < 0.1f) frac = 0.1f; else if (frac > 0.8f) frac = 0.8f;

	int half_w = (int)(w * frac * 0.5f);
	int half_h = (int)(h * frac * 0.5f);
	int x0 = (int)(w * cx) - half_w;
	int x1 = (int)(w * cx) + half_w;
	int y0 = (int)(h * cy) - half_h;
	int y1 = (int)(h * cy) + half_h;
	if (x0 < 1) x0 = 1;
	if (y0 < 1) y0 = 1;
	if (x1 > (int)w - 2) x1 = (int)w - 2;
	if (y1 > (int)h - 2) y1 = (int)h - 2;

	double acc = 0.0;
	uint64_t cnt = 0;
	for (int y = y0; y < y1; y += 2) {
		const uint8_t *row = rgb + (size_t)y * w * 3U;
		const uint8_t *row_d = rgb + (size_t)(y + 1) * w * 3U;
		for (int x = x0; x < x1; x += 2) {
			int g = row[(size_t)x * 3U + 1U];
			int gx = g - (int)row[(size_t)(x + 1) * 3U + 1U];
			int gy = g - (int)row_d[(size_t)x * 3U + 1U];
			acc += (double)(gx * gx + gy * gy);
			cnt++;
		}
	}
	return cnt ? (float)(acc / (double)cnt) : -1.0f;
}
