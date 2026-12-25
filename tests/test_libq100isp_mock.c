// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host-side C regression test for libq100isp.c using an in-process mock V4L2
 * device (builds with -fsanitize=address,undefined, requires zero root/hardware).
 *
 * Tests:
 *  1. Rejects mismatched FourCC on VIDIOC_S_FMT
 *  2. Rejects V4L2_BUF_FLAG_ERROR frames (returns -EIO, still re-queues buffer)
 *  3. Rejects truncated bytesused=1 frames (returns -EIO, still re-queues buffer)
 *  4. Rejects out-of-range buf.index (returns -EIO)
 *  5. Propagates VIDIOC_QBUF failure (-EIO)
 *  6. Rejects undersized out_cap (-ENOSPC)
 *  7. Verifies true full-resolution bilinear (step=0) & preview (step=2) across
 *     Rear (2328x1748) & Front (3264x2448) x {0, 90, 180, 270} deg rotations
 *  8. Verifies q100_focus_score discriminates sharp pattern vs flat image
 */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdarg.h>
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

static struct {
	uint32_t width;
	uint32_t height;
	uint32_t bpl;
	uint32_t fourcc_override;
	uint32_t dq_flags;
	uint32_t dq_bytesused;
	uint32_t dq_index;
	int fail_qbuf_after_dq;
	int qbuf_calls;
	uint8_t *backing;
	size_t backing_len;
} mock_v4l;

static int mock_open(const char *path, int flags, ...)
{
	(void)path;
	(void)flags;
	return 42;
}

static int mock_close(int fd)
{
	(void)fd;
	return 0;
}

static int mock_select(int nfds, fd_set *rfds, fd_set *wfds, fd_set *efds, struct timeval *tv)
{
	(void)nfds; (void)rfds; (void)wfds; (void)efds; (void)tv;
	return 1;
}

static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	(void)addr; (void)prot; (void)flags; (void)fd; (void)off;
	assert(len <= mock_v4l.backing_len);
	return mock_v4l.backing;
}

static int mock_munmap(void *addr, size_t len)
{
	(void)addr; (void)len;
	return 0;
}

static int mock_ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	va_start(ap, req);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	(void)fd;

	switch (req) {
	case VIDIOC_S_FMT: {
		struct v4l2_format *f = arg;
		f->fmt.pix.width = mock_v4l.width;
		f->fmt.pix.height = mock_v4l.height;
		f->fmt.pix.pixelformat = mock_v4l.fourcc_override ? mock_v4l.fourcc_override
								  : V4L2_PIX_FMT_MTISP_SRGGB10;
		f->fmt.pix.bytesperline = mock_v4l.bpl;
		f->fmt.pix.sizeimage = mock_v4l.bpl * mock_v4l.height;
		return 0;
	}
	case VIDIOC_REQBUFS: {
		struct v4l2_requestbuffers *r = arg;
		r->count = 2;
		return 0;
	}
	case VIDIOC_QUERYBUF: {
		struct v4l2_buffer *b = arg;
		b->length = mock_v4l.bpl * mock_v4l.height;
		b->m.offset = 0;
		return 0;
	}
	case VIDIOC_QBUF:
		mock_v4l.qbuf_calls++;
		if (mock_v4l.fail_qbuf_after_dq && mock_v4l.qbuf_calls > 2) {
			errno = EIO;
			return -1;
		}
		return 0;
	case VIDIOC_DQBUF: {
		struct v4l2_buffer *b = arg;
		b->index = mock_v4l.dq_index;
		b->flags = mock_v4l.dq_flags;
		b->bytesused = mock_v4l.dq_bytesused;
		return 0;
	}
	case VIDIOC_STREAMON:
	case VIDIOC_STREAMOFF:
		return 0;
	default:
		errno = ENOTTY;
		return -1;
	}
}

#define open mock_open
#define close mock_close
#define select mock_select
#define mmap mock_mmap
#define munmap mock_munmap
#define ioctl mock_ioctl
#include "../apps/q100-camera/libq100isp.c"
#undef open
#undef close
#undef select
#undef mmap
#undef munmap
#undef ioctl

static void fill_mtk_raw10(uint8_t *buf, uint32_t w, uint32_t h, uint32_t bpl, uint16_t val)
{
	memset(buf, 0, (size_t)bpl * h);
	for (uint32_t y = 0; y < h; y++) {
		uint8_t *row = buf + (size_t)y * bpl;
		for (uint32_t g = 0; g < w / 4U; g++) {
			uint64_t pack = (uint64_t)(val & 0x3ffU) |
					((uint64_t)(val & 0x3ffU) << 10) |
					((uint64_t)(val & 0x3ffU) << 20) |
					((uint64_t)(val & 0x3ffU) << 30);
			uint8_t *p = row + (size_t)g * 5U;
			p[0] = (uint8_t)(pack & 0xffU);
			p[1] = (uint8_t)((pack >> 8) & 0xffU);
			p[2] = (uint8_t)((pack >> 16) & 0xffU);
			p[3] = (uint8_t)((pack >> 24) & 0xffU);
			p[4] = (uint8_t)((pack >> 32) & 0xffU);
		}
	}
}

static void setup_mock(uint32_t w, uint32_t h)
{
	memset(&mock_v4l, 0, sizeof(mock_v4l));
	mock_v4l.width = w;
	mock_v4l.height = h;
	mock_v4l.bpl = (((w / 4U) * 5U) + 15U) & ~15U;
	mock_v4l.backing_len = (size_t)mock_v4l.bpl * h;
	mock_v4l.backing = malloc(mock_v4l.backing_len);
	assert(mock_v4l.backing != NULL);
	fill_mtk_raw10(mock_v4l.backing, w, h, mock_v4l.bpl, 400);
	mock_v4l.dq_bytesused = (uint32_t)mock_v4l.backing_len;
}

static void teardown_mock(void)
{
	free(mock_v4l.backing);
	mock_v4l.backing = NULL;
}

int main(void)
{
	float luma = 0.0f;
	uint32_t ow = 0, oh = 0;

	/* 1. Reject wrong FourCC */
	setup_mock(2328, 1748);
	mock_v4l.fourcc_override = V4L2_PIX_FMT_SRGGB10P;
	assert(q100_cam_open("/dev/mock0", 2328, 1748) == NULL);
	teardown_mock();

	/* 2. Reject V4L2_BUF_FLAG_ERROR and truncated bytesused=1 (must still QBUF!) */
	setup_mock(2328, 1748);
	struct q100_cam_ctx *ctx = q100_cam_open("/dev/mock0", 2328, 1748);
	assert(ctx != NULL);
	size_t out_cap = 2328U * 1748U * 3U;
	uint8_t *out = malloc(out_cap);
	assert(out != NULL);

	mock_v4l.dq_flags = V4L2_BUF_FLAG_ERROR;
	mock_v4l.dq_bytesused = 1;
	int before_q = mock_v4l.qbuf_calls;
	assert(q100_cam_grab_rgb(ctx, out, out_cap, 2, 0, 0, &luma, &ow, &oh) == -EIO);
	assert(mock_v4l.qbuf_calls == before_q + 1);

	/* 3. Truncated bytesused without ERROR flag still rejected */
	mock_v4l.dq_flags = 0;
	mock_v4l.dq_bytesused = 100;
	before_q = mock_v4l.qbuf_calls;
	assert(q100_cam_grab_rgb(ctx, out, out_cap, 2, 0, 0, &luma, &ow, &oh) == -EIO);
	assert(mock_v4l.qbuf_calls == before_q + 1);

	/* 4. Out-of-range buf.index rejected */
	mock_v4l.dq_bytesused = (uint32_t)mock_v4l.backing_len;
	mock_v4l.dq_index = 99;
	assert(q100_cam_grab_rgb(ctx, out, out_cap, 2, 0, 0, &luma, &ow, &oh) == -EIO);
	mock_v4l.dq_index = 0;

	/* 5. Undersized out_cap rejected with -ENOSPC */
	assert(q100_cam_grab_rgb(ctx, out, 1024, 0, 0, 0, &luma, &ow, &oh) == -ENOSPC);

	/* 6. QBUF failure propagated */
	mock_v4l.fail_qbuf_after_dq = 1;
	assert(q100_cam_grab_rgb(ctx, out, out_cap, 2, 0, 0, &luma, &ow, &oh) == -EIO);
	mock_v4l.fail_qbuf_after_dq = 0;

	q100_cam_close(ctx);
	free(out);
	teardown_mock();

	/* 7. Full 16-case dimension & rotation matrix (Rear & Front x step 0/2 x rot 0/90/180/270) */
	const uint32_t dims[2][2] = { { 2328, 1748 }, { 3264, 2448 } };
	const int steps[2] = { 0, 2 };
	const int rots[4] = { 0, 90, 180, 270 };
	size_t max_cap = 3264U * 2448U * 3U;
	uint8_t *big = malloc(max_cap);
	assert(big != NULL);

	for (int d = 0; d < 2; d++) {
		uint32_t w = dims[d][0], h = dims[d][1];
		setup_mock(w, h);
		ctx = q100_cam_open("/dev/mock0", w, h);
		assert(ctx != NULL);
		for (int s = 0; s < 2; s++) {
			int step = steps[s];
			uint32_t ew = (step == 0) ? w : (w / (2U * (uint32_t)step));
			uint32_t eh = (step == 0) ? h : (h / (2U * (uint32_t)step));
			for (int r = 0; r < 4; r++) {
				int rot = rots[r];
				int rc = q100_cam_grab_rgb(ctx, big, max_cap, step, rot, d, &luma, &ow, &oh);
				assert(rc == 0);
				uint32_t exp_w = (rot == 90 || rot == 270) ? eh : ew;
				uint32_t exp_h = (rot == 90 || rot == 270) ? ew : eh;
				assert(ow == exp_w && oh == exp_h);
				assert(luma > 300.0f && luma < 360.0f);
			}
		}
		q100_cam_close(ctx);
		teardown_mock();
	}

	/* 8. Focus sharpness metric: checkerboard >> flat image */
	uint32_t fw = 128, fh = 128;
	uint8_t *flat = calloc(fw * fh * 3U, 1);
	uint8_t *sharp = calloc(fw * fh * 3U, 1);
	assert(flat && sharp);
	memset(flat, 128, fw * fh * 3U);
	for (uint32_t y = 0; y < fh; y++) {
		for (uint32_t x = 0; x < fw; x++) {
			uint8_t v = (((x >> 1) + (y >> 1)) & 1U) ? 240 : 20;
			sharp[(y * fw + x) * 3U + 1U] = v;
		}
	}
	float sf = q100_focus_score(flat, fw, fh, 0.5f, 0.5f, 0.4f);
	float ss = q100_focus_score(sharp, fw, fh, 0.5f, 0.5f, 0.4f);
	assert(sf >= 0.0f && sf < 1.0f);
	assert(ss > 10000.0f);
	assert(q100_focus_score(NULL, 0, 0, 0.5f, 0.5f, 0.4f) < 0.0f);

	/* 9. Direct 10-bit RAW focus score + error rejection */
	setup_mock(2328, 1748);
	ctx = q100_cam_open("/dev/mock0", 2328, 1748);
	assert(ctx != NULL);
	float rscore = -1.0f;
	assert(q100_cam_grab_focus_raw(ctx, 0.5f, 0.5f, 0.28f, 0, 0, &rscore) == 0);
	assert(rscore >= 0.0f && rscore < 1.0f);
	mock_v4l.dq_flags = V4L2_BUF_FLAG_ERROR;
	assert(q100_cam_grab_focus_raw(ctx, 0.5f, 0.5f, 0.28f, 90, 0, &rscore) == -EIO);
	assert(rscore < 0.0f);
	q100_cam_close(ctx);
	teardown_mock();

	free(flat);
	free(sharp);
	free(big);
	printf("PASS: all libq100isp C regression tests succeeded!\n");
	return 0;
}
