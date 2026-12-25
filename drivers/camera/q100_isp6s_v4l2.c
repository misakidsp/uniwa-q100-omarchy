// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6789 ISP6s CAMSV2/CAMSV3/CAM_A V4L2 RAW Capture Driver (UNIWA Q100)
 *
 * Captures MIPI CSI-2 RAW10 frames directly into 32-bit physically contiguous
 * DMA CMA buffers via SMI LARB13 / LARB16.
 *
 * NOTE (Mainline Bring-up Workaround):
 * Upstream Linux 7.3 lacks mtk_iommu support for MT6789, so SMI LARBs operate
 * in direct 32-bit physical-address bypass mode (F_MMU_EN=0) backed by CMA.
 * Migrating to standard IOMMU-backed DMA mapping + mtk-smi LARB management
 * remains a follow-up once MT6789 IOMMU support lands upstream.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <media/media-device.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#include "q100_cam_v4l2.h"

#define ISP6S_DEFAULT_WIDTH		2328
#define ISP6S_DEFAULT_HEIGHT		1748
#define ISP6S_CAMA_DEFAULT_WIDTH	4656
#define ISP6S_CAMA_DEFAULT_HEIGHT	3496
#define ISP6S_RECOVERY_ERR_THRESH	4U

enum isp6s_node_kind {
	ISP6S_NODE_NONE = 0,
	ISP6S_NODE_CAMSV_RAW,
	ISP6S_NODE_CAMA_RAW,
};

struct isp6s_fmt_info {
	u32 fourcc;
	u32 bpp; /* 10 */
	const char *desc;
};

struct isp6s_mode_size {
	u32 width;
	u32 height;
};

/* Dedicated MTK ISP6s 40-bit LE packed RAW10 only (avoids misadvertising standard MIPI SRGGB10P) */
static const struct isp6s_fmt_info isp6s_raw_formats[] = {
	{ V4L2_PIX_FMT_MTISP_SRGGB10, 10, "10-bit Bayer RGRG/GBGB (MTK LE)" },
};

/* Verified Q100 sensor modes on CAMSV2 (<= 4096 px width limit) */
static const struct isp6s_mode_size isp6s_camsv_modes[] = {
	{ 2328, 1748 }, /* Rear IMX298 preview/capture (CSI1, 4-lane) */
	{ 3264, 2448 }, /* Front GC08A8 8MP (CSI0, 4-lane) */
	{ 2104, 1560 }, /* Fallback IMX135 */
};

/* Verified Q100 sensor modes on CAM_A */
static const struct isp6s_mode_size isp6s_cama_modes[] = {
	{ 2328, 1748 },
	{ 3264, 2448 },
	{ 4656, 3496 }, /* Rear IMX298 16MP */
};

static void isp6s_snap_mode(bool is_cama, u32 *w, u32 *h)
{
	const struct isp6s_mode_size *modes = is_cama ? isp6s_cama_modes : isp6s_camsv_modes;
	size_t n = is_cama ? ARRAY_SIZE(isp6s_cama_modes) : ARRAY_SIZE(isp6s_camsv_modes);
	size_t i, best = 0;
	u64 best_dist = U64_MAX;

	for (i = 0; i < n; i++) {
		s64 dw = (s64)*w - (s64)modes[i].width;
		s64 dh = (s64)*h - (s64)modes[i].height;
		u64 dist = (u64)(dw * dw + dh * dh);
		if (dist < best_dist) {
			best_dist = dist;
			best = i;
		}
	}
	*w = modes[best].width;
	*h = modes[best].height;
}

static const struct isp6s_fmt_info *isp6s_find_fmt(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(isp6s_raw_formats); i++) {
		if (isp6s_raw_formats[i].fourcc == fourcc)
			return &isp6s_raw_formats[i];
	}
	return &isp6s_raw_formats[0];
}

struct isp6s_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
	dma_addr_t dma_addr;
	u64 sof_mono_ns;
	bool latched;
};

struct isp6s_video_node {
	struct q100_isp6s *isp;
	struct video_device vdev;
	struct media_pad pad;
	struct vb2_queue queue;
	struct mutex lock;
	spinlock_t buf_lock;
	struct list_head pending;
	struct isp6s_buffer *active;
	struct isp6s_buffer *next;
	struct work_struct recovery_work;
	void __iomem *regs;
	int irq;
	enum isp6s_node_kind kind;
	bool registered;
	bool irq_requested;
	bool irq_enabled;
	bool hw_active;
	bool streaming;
	u32 pixelformat;
	u32 bpp;
	u32 width;
	u32 height;
	u32 bytesperline;
	u32 sizeimage;
	u32 sequence;
	u32 irq_count;
	u32 sof_count;
	u32 done_count;
	u32 error_count;
	u32 drop_count;
	u32 consecutive_errors;
	u32 recovery_count;
	u32 last_int_status;
	dma_addr_t last_dma_addr;
	u32 stream_gen;
	u32 recovery_gen;
	u64 last_sof_mono_ns;
};

struct q100_isp6s {
	struct device *dev;
	struct device *pd_cam;
	struct device *pd_cama;
	struct device *smi_disp_dev;
	struct device *smi_cam0_dev;
	struct device *smi_cam1_dev;
	void __iomem *larb13_regs;
	void __iomem *larb16_regs;
	bool multi_pd;
	struct media_device mdev;
	struct v4l2_device v4l2_dev;
	struct v4l2_async_notifier notifier;
	struct v4l2_subdev *seninf_sd;
	struct clk_bulk_data *camsv_clks;
	int num_camsv_clks;
	struct clk_bulk_data *cama_clks;
	int num_cama_clks;
	struct mutex stream_lock;
	unsigned long active_nodes;
	struct isp6s_video_node raw_node;
	struct isp6s_video_node cama_node;
};

static const char *const isp6s_camsv_clk_names[] = {
	"cam",
	"camtg",
	"camsv1",
	"camsv2",
	"camsv3",
	"larb13",
	"larb14",
	"seninf",
	"cam2mm_gals",
	"camtm",
};

static const char *const isp6s_cama_clk_names[] = {
	"rawa_larbx",
	"rawa_cam",
	"rawa_camtg",
};

static inline struct isp6s_buffer *to_isp6s_buf(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct isp6s_buffer, vb);
}

static inline bool isp6s_node_is_cama(const struct isp6s_video_node *node)
{
	return node->kind == ISP6S_NODE_CAMA_RAW;
}

#define SMI_LARB_OSTDL_PORTx(id)	(0x200U + (((id) & 0x1fU) << 2))
#define SMI_LARB_NONSEC_CON(id)		(0x380U + ((id) * 4U))
#define SMI_LARB_F_MMU_EN		BIT(0)

static const u8 q100_larb13_ostd[] = {
	0x2, 0xc, 0xc, 0x1, 0x1, 0x1, 0x6, 0x6, 0x6, 0x12, 0x6, 0x1,
};

static const u8 q100_larb16_ostd[] = {
	0x28, 0x14, 0x2, 0xc, 0x18, 0x4, 0x28, 0x14, 0x4,
	0x4, 0x4, 0x2, 0x4, 0x2, 0x8, 0x4, 0x4,
};

static void isp6s_config_larb_pa(void __iomem *base, const u8 *ostd, size_t count)
{
	size_t i;
	u32 val;

	if (!base)
		return;
	for (i = 0; i < count; i++) {
		writel_relaxed(ostd[i], base + SMI_LARB_OSTDL_PORTx(i));
		val = readl_relaxed(base + SMI_LARB_NONSEC_CON(i));
		val &= ~SMI_LARB_F_MMU_EN;
		writel_relaxed(val, base + SMI_LARB_NONSEC_CON(i));
	}
	wmb();
}

static int isp6s_power_get(struct q100_isp6s *isp, bool need_cama)
{
	struct device *cam_dev = isp->pd_cam ? isp->pd_cam : isp->dev;
	int ret;

	ret = pm_runtime_resume_and_get(cam_dev);
	if (ret < 0)
		return ret;

	if (need_cama && isp->pd_cama) {
		ret = pm_runtime_resume_and_get(isp->pd_cama);
		if (ret < 0)
			goto err_cam_pd;
	}

	ret = clk_bulk_prepare_enable(isp->num_camsv_clks, isp->camsv_clks);
	if (ret)
		goto err_cama_pd;

	if (need_cama && isp->num_cama_clks > 0) {
		ret = clk_bulk_prepare_enable(isp->num_cama_clks, isp->cama_clks);
		if (ret)
			goto err_camsv_clk;
	}

	if (isp->smi_cam0_dev) {
		ret = pm_runtime_resume_and_get(isp->smi_cam0_dev);
		if (ret < 0)
			goto err_cama_clk;
	}

	if (need_cama && isp->smi_cam1_dev) {
		ret = pm_runtime_resume_and_get(isp->smi_cam1_dev);
		if (ret < 0)
			goto err_smi0;
	}

	/* Program LARB13/16 OSTD + physical-address bypass mode directly (avoids NULL larb->mmu bug in mtk-smi) */
	isp6s_config_larb_pa(isp->larb13_regs, q100_larb13_ostd, ARRAY_SIZE(q100_larb13_ostd));
	if (need_cama)
		isp6s_config_larb_pa(isp->larb16_regs, q100_larb16_ostd, ARRAY_SIZE(q100_larb16_ostd));

	return 0;

err_smi0:
	if (isp->smi_cam0_dev)
		pm_runtime_put(isp->smi_cam0_dev);
err_cama_clk:
	if (need_cama && isp->num_cama_clks > 0)
		clk_bulk_disable_unprepare(isp->num_cama_clks, isp->cama_clks);
err_camsv_clk:
	clk_bulk_disable_unprepare(isp->num_camsv_clks, isp->camsv_clks);
err_cama_pd:
	if (need_cama && isp->pd_cama)
		pm_runtime_put(isp->pd_cama);
err_cam_pd:
	pm_runtime_put(cam_dev);
	return ret;
}

static void isp6s_power_put(struct q100_isp6s *isp, bool need_cama)
{
	struct device *cam_dev = isp->pd_cam ? isp->pd_cam : isp->dev;

	if (need_cama && isp->smi_cam1_dev)
		pm_runtime_put(isp->smi_cam1_dev);
	if (isp->smi_cam0_dev)
		pm_runtime_put(isp->smi_cam0_dev);
	if (need_cama && isp->num_cama_clks > 0)
		clk_bulk_disable_unprepare(isp->num_cama_clks, isp->cama_clks);
	clk_bulk_disable_unprepare(isp->num_camsv_clks, isp->camsv_clks);
	if (need_cama && isp->pd_cama)
		pm_runtime_put(isp->pd_cama);
	pm_runtime_put(cam_dev);
}

static void camsv_hw_reset(void __iomem *regs)
{
	u32 val;

	writel(0x0, regs + CAMSV_REG_SW_CTL);
	writel(0x1, regs + CAMSV_REG_SW_CTL);
	readl_poll_timeout_atomic(regs + CAMSV_REG_SW_CTL, val,
				  (val & 0x3U) == 0x3U, 10, 5000);
	writel(0x4, regs + CAMSV_REG_SW_CTL);
	writel(0x0, regs + CAMSV_REG_SW_CTL);
}

static void cama_hw_reset(void __iomem *regs)
{
	u32 val;

	writel(0x0, regs + CAMA_REG_CTL_SW_CTL);
	writel(0x1, regs + CAMA_REG_CTL_SW_CTL);
	readl_poll_timeout_atomic(regs + CAMA_REG_CTL_SW_CTL, val,
				  (val & 0x2U) == 0x2U, 10, 5000);
	writel(0x4, regs + CAMA_REG_CTL_SW_CTL);
	writel(0x0, regs + CAMA_REG_CTL_SW_CTL);
}

static void isp6s_write_dma_addr(struct isp6s_video_node *node, dma_addr_t dma_addr)
{
	node->last_dma_addr = dma_addr;
	if (isp6s_node_is_cama(node)) {
		writel(lower_32_bits(dma_addr), node->regs + CAMA_REG_IMGO_BASE_ADDR);
		writel(0, node->regs + CAMA_REG_IMGO_OFST_ADDR);
	} else {
		writel(lower_32_bits(dma_addr), node->regs + CAMSV_REG_IMGO_BASE_ADDR);
		writel(0, node->regs + CAMSV_REG_IMGO_OFST_ADDR);
		writel(readl(node->regs + CAMSV_REG_FBC_RCNT_INC) | BIT(0),
		       node->regs + CAMSV_REG_FBC_RCNT_INC);
	}
}

static void isp6s_arm_initial_locked(struct isp6s_video_node *node)
{
	struct isp6s_buffer *buf;

	if (node->active || list_empty(&node->pending))
		return;
	buf = list_first_entry(&node->pending, struct isp6s_buffer, list);
	list_del(&buf->list);
	buf->sof_mono_ns = 0;
	buf->latched = false;
	node->active = buf;
	isp6s_write_dma_addr(node, buf->dma_addr);
}

static void isp6s_arm_next_locked(struct isp6s_video_node *node)
{
	struct isp6s_buffer *buf;

	if (!node->active || node->next || list_empty(&node->pending))
		return;
	buf = list_first_entry(&node->pending, struct isp6s_buffer, list);
	list_del(&buf->list);
	buf->sof_mono_ns = 0;
	buf->latched = false;
	node->next = buf;
	isp6s_write_dma_addr(node, buf->dma_addr);
}

static void isp6s_handle_irq_events(struct isp6s_video_node *node,
				    u32 raw_status, bool got_done,
				    bool got_sof, bool got_err)
{
	u64 now_mono_ns = 0;
	bool need_recovery = false;
	unsigned long flags;

	if (got_sof || got_done)
		now_mono_ns = ktime_get_ns();

	spin_lock_irqsave(&node->buf_lock, flags);
	node->irq_count++;
	node->last_int_status = raw_status;
	if (got_sof)
		node->sof_count++;
	if (got_done)
		node->done_count++;
	if (got_err) {
		node->error_count++;
		node->consecutive_errors++;
		if (node->consecutive_errors >= ISP6S_RECOVERY_ERR_THRESH)
			need_recovery = true;
	}

	if (got_done && node->active) {
		if (node->active->latched && node->next) {
			struct isp6s_buffer *done = node->active;

			node->active = node->next;
			node->next = NULL;
			done->vb.vb2_buf.timestamp = done->sof_mono_ns ? done->sof_mono_ns
								       : (node->last_sof_mono_ns
									  ? node->last_sof_mono_ns
									  : now_mono_ns);
			done->vb.sequence = node->sequence++;
			done->vb.field = V4L2_FIELD_NONE;
			vb2_set_plane_payload(&done->vb.vb2_buf, 0, node->sizeimage);
			vb2_buffer_done(&done->vb.vb2_buf,
					got_err ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
			if (!got_err)
				node->consecutive_errors = 0;
		} else {
			node->drop_count++;
		}
	}

	if (got_sof) {
		if (node->active && node->active->latched && node->next) {
			struct isp6s_buffer *stale = node->active;

			node->active = node->next;
			node->next = NULL;
			stale->vb.vb2_buf.timestamp = stale->sof_mono_ns ? stale->sof_mono_ns
									 : now_mono_ns;
			stale->vb.sequence = node->sequence++;
			stale->vb.field = V4L2_FIELD_NONE;
			vb2_set_plane_payload(&stale->vb.vb2_buf, 0, node->sizeimage);
			vb2_buffer_done(&stale->vb.vb2_buf, VB2_BUF_STATE_ERROR);
		}
		node->last_sof_mono_ns = now_mono_ns;
		if (node->active) {
			node->active->latched = true;
			node->active->sof_mono_ns = now_mono_ns;
		}
		isp6s_arm_next_locked(node);
	}
	spin_unlock_irqrestore(&node->buf_lock, flags);

	if (need_recovery && READ_ONCE(node->hw_active)) {
		WRITE_ONCE(node->recovery_gen, READ_ONCE(node->stream_gen));
		schedule_work(&node->recovery_work);
	}
}

static irqreturn_t camsv_irq_handler(int irq, void *priv)
{
	struct isp6s_video_node *node = priv;
	u32 status;

	if (!READ_ONCE(node->hw_active))
		return IRQ_NONE;

	status = readl(node->regs + CAMSV_REG_INT_STATUS);
	if (!status)
		return IRQ_NONE;

	isp6s_handle_irq_events(node, status,
				!!(status & CAMSV_INT_HW_PASS1_DONE),
				!!(status & CAMSV_INT_SOF),
				!!(status & CAMSV_INT_ERR_MASK));
	return IRQ_HANDLED;
}

static irqreturn_t cama_irq_handler(int irq, void *priv)
{
	struct isp6s_video_node *node = priv;
	u32 status, dma_status, warn_status;

	if (!READ_ONCE(node->hw_active))
		return IRQ_NONE;

	status = readl(node->regs + CAMA_REG_CTL_RAW_INT_STATUS);
	dma_status = readl(node->regs + CAMA_REG_CTL_RAW_INT2_STATUS);
	warn_status = readl(node->regs + CAMA_REG_CTL_RAW_INT5_STATUS);
	if (!status && !dma_status && !warn_status)
		return IRQ_NONE;

	isp6s_handle_irq_events(node, status,
				!!(dma_status & CAMA_INT2_IMGO_DONE),
				!!(status & CAMA_INT_SOF),
				!!((status & CAMA_INT_ERR_MASK) ||
				   (warn_status & CAMA_INT5_IMGO_ERR)));
	return IRQ_HANDLED;
}

static void isp6s_configure_hw_start(struct isp6s_video_node *node)
{
	bool is_raw8 = (node->bpp == 8);
	unsigned long flags;

	if (isp6s_node_is_cama(node)) {
		cama_hw_reset(node->regs);
		writel(0, node->regs + CAMA_REG_CTL_RAW_INT_EN);
		writel(0, node->regs + CAMA_REG_CTL_RAW_INT2_EN);
		writel(0, node->regs + CAMA_REG_CTL_RAW_INT5_EN);
		writel(readl(node->regs + CAMA_REG_CTL_MISC) &
		       ~(CAMA_CTL_MISC_DB_EN | CAMA_CTL_MISC_DB_HOLD),
		       node->regs + CAMA_REG_CTL_MISC);
		writel(0, node->regs + CAMA_REG_CTL_TWIN_STATUS);
		writel(CAMA_CTL_SEL_IMG_TG, node->regs + CAMA_REG_CTL_SEL);
		writel(0, node->regs + CAMA_REG_CTL_SEL2);
		writel(CAMA_CTL_FMT_IMGO_RAW10P | CAMA_CTL_FMT_TG_RAW10,
		       node->regs + CAMA_REG_CTL_FMT_SEL);
		writel(0, node->regs + CAMA_REG_CTL_FMT2_SEL);
		writel(CAMA_CTL_EN_TG_R1 | CAMA_CTL_EN_SEP_R1 |
		       CAMA_CTL_EN_PAK_R1 | CAMA_CTL_EN_CRP_R3,
		       node->regs + CAMA_REG_CTL_EN);
		writel(0, node->regs + CAMA_REG_CTL_EN2);
		writel(0, node->regs + CAMA_REG_CTL_EN3);
		writel(CAMA_CTL_DMA_IMGO_R1, node->regs + CAMA_REG_CTL_DMA_EN);
		writel(0, node->regs + CAMA_REG_CTL_DMA2_EN);
		writel(0, node->regs + CAMA_REG_DMA_FH_EN1);
		writel((readl(node->regs + CAMA_REG_PAK_R1_CONT) & ~(0x1fU << 16)) | (9U << 16),
		       node->regs + CAMA_REG_PAK_R1_CONT);
		writel(CAMA_SEP_R1_SRAM_DEF, node->regs + CAMA_REG_SEP_R1_CTL);
		writel((node->width - 1U) << 16, node->regs + CAMA_REG_SEP_R1_CROP);
		writel(node->height, node->regs + CAMA_REG_SEP_R1_VSIZE);
		writel((node->width - 1U) << 16, node->regs + CAMA_REG_CRP_R3_X_POS);
		writel((node->height - 1U) << 16, node->regs + CAMA_REG_CRP_R3_Y_POS);
		writel(node->width << 16, node->regs + CAMA_REG_TG_SEN_GRAB_PXL);
		writel(node->height << 16, node->regs + CAMA_REG_TG_SEN_GRAB_LIN);
		writel(ISP6S_TG_SEN_MODE_TIME_STP, node->regs + CAMA_REG_TG_SEN_MODE);
		writel(0, node->regs + CAMA_REG_IMGO_OFST_ADDR);
		writel(node->bytesperline - 1U, node->regs + CAMA_REG_IMGO_XSIZE);
		writel(node->height - 1U, node->regs + CAMA_REG_IMGO_YSIZE);
		writel(node->bytesperline, node->regs + CAMA_REG_IMGO_STRIDE);
		writel(ISP6S_V3_IMGO_DRS, node->regs + CAMA_REG_IMGO_DRS);
		writel(ISP6S_V3_IMGO_CON, node->regs + CAMA_REG_IMGO_CON);
		writel(ISP6S_V3_IMGO_CON2, node->regs + CAMA_REG_IMGO_CON2);
		writel(ISP6S_V3_IMGO_CON3, node->regs + CAMA_REG_IMGO_CON3);
		writel(0, node->regs + CAMA_REG_IMGO_CROP);
		writel(ISP6S_FBC_RESET, node->regs + CAMA_REG_FBC_IMGO_CTL1);
		writel(0, node->regs + CAMA_REG_FBC_IMGO_CTL1);

		spin_lock_irqsave(&node->buf_lock, flags);
		isp6s_arm_initial_locked(node);
		spin_unlock_irqrestore(&node->buf_lock, flags);

		writel((readl(node->regs + CAMA_REG_CTL_MISC) & ~CAMA_CTL_MISC_DB_HOLD) |
		       CAMA_CTL_MISC_DB_EN,
		       node->regs + CAMA_REG_CTL_MISC);

		(void)readl(node->regs + CAMA_REG_CTL_RAW_INT_STATUS);
		(void)readl(node->regs + CAMA_REG_CTL_RAW_INT2_STATUS);
		(void)readl(node->regs + CAMA_REG_CTL_RAW_INT5_STATUS);

		WRITE_ONCE(node->hw_active, true);
		smp_wmb();
		writel(CAMA_INT_CAPTURE_MASK, node->regs + CAMA_REG_CTL_RAW_INT_EN);
		writel(CAMA_INT2_IMGO_DONE, node->regs + CAMA_REG_CTL_RAW_INT2_EN);
		writel(CAMA_INT5_IMGO_ERR, node->regs + CAMA_REG_CTL_RAW_INT5_EN);
		if (!node->irq_enabled) {
			enable_irq(node->irq);
			node->irq_enabled = true;
		}
		writel(ISP6S_TG_SEN_MODE_CMOS_EN | ISP6S_TG_SEN_MODE_TIME_STP,
		       node->regs + CAMA_REG_TG_SEN_MODE);
		writel(BIT(0), node->regs + CAMA_REG_TG_VF_CON);
		return;
	}

	camsv_hw_reset(node->regs);
	writel(0, node->regs + CAMSV_REG_INT_EN);
	writel(readl(node->regs + CAMSV_REG_SPARE0) & ~0x80U,
	       node->regs + CAMSV_REG_SPARE0);
	writel(readl(node->regs + CAMSV_REG_CLK_EN) | 0x8005U,
	       node->regs + CAMSV_REG_CLK_EN);
	writel(CAMSV_MOD_TG_EN | CAMSV_MOD_PAK_EN | CAMSV_MOD_IMGO_EN |
	       CAMSV_MOD_DB_LOAD_SRC,
	       node->regs + CAMSV_REG_MODULE_EN);
	writel(is_raw8 ? CAMSV_FMT_RAW8 : CAMSV_FMT_RAW10,
	       node->regs + CAMSV_REG_FMT_SEL);
	writel(is_raw8 ? CAMSV_PAK_RAW8 : CAMSV_PAK_RAW10,
	       node->regs + CAMSV_REG_PAK);
	writel((readl(node->regs + CAMSV_REG_TG_PATH_CFG) & ~0x001f0000U) | 0x000e0000U,
	       node->regs + CAMSV_REG_TG_PATH_CFG);
	writel(0, node->regs + CAMSV_REG_DMA_FH_EN);
	writel(node->width << 16, node->regs + CAMSV_REG_TG_SEN_GRAB_PXL);
	writel(node->height << 16, node->regs + CAMSV_REG_TG_SEN_GRAB_LIN);
	writel(ISP6S_TG_SEN_MODE_TIME_STP | ISP6S_TG_SEN_MODE_DBL_DATA_BUS,
	       node->regs + CAMSV_REG_TG_SEN_MODE);
	writel(0, node->regs + CAMSV_REG_IMGO_OFST_ADDR);
	writel(node->bytesperline - 1U, node->regs + CAMSV_REG_IMGO_XSIZE);
	writel(node->height - 1U, node->regs + CAMSV_REG_IMGO_YSIZE);
	writel((node->bytesperline & 0xffffU) | BIT(27) | (0x03U << 16),
	       node->regs + CAMSV_REG_IMGO_STRIDE);
	writel(CAMSV_IMGO_CON_VAL, node->regs + CAMSV_REG_IMGO_CON);
	writel(CAMSV_IMGO_CON2_VAL, node->regs + CAMSV_REG_IMGO_CON2);
	writel(CAMSV_IMGO_CON3_VAL, node->regs + CAMSV_REG_IMGO_CON3);
	writel(0, node->regs + CAMSV_REG_IMGO_CROP);
	writel(ISP6S_FBC_RESET, node->regs + CAMSV_REG_FBC_IMGO_CTL1);
	writel(CAMSV_FBC_ENABLE, node->regs + CAMSV_REG_FBC_IMGO_CTL1);

	spin_lock_irqsave(&node->buf_lock, flags);
	isp6s_arm_initial_locked(node);
	spin_unlock_irqrestore(&node->buf_lock, flags);

	writel(CAMSV_MOD_TG_EN | CAMSV_MOD_PAK_EN | CAMSV_MOD_IMGO_EN |
	       CAMSV_MOD_DB_LOAD_SRC | CAMSV_MOD_DB_EN,
	       node->regs + CAMSV_REG_MODULE_EN);

	(void)readl(node->regs + CAMSV_REG_INT_STATUS);

	WRITE_ONCE(node->hw_active, true);
	smp_wmb();
	writel(CAMSV_INT_CAPTURE_MASK, node->regs + CAMSV_REG_INT_EN);
	if (!node->irq_enabled) {
		enable_irq(node->irq);
		node->irq_enabled = true;
	}
	writel(ISP6S_TG_SEN_MODE_CMOS_EN | ISP6S_TG_SEN_MODE_TIME_STP |
	       ISP6S_TG_SEN_MODE_DBL_DATA_BUS,
	       node->regs + CAMSV_REG_TG_SEN_MODE);
	writel(BIT(0), node->regs + CAMSV_REG_TG_VF_CON);
}

static void isp6s_configure_hw_stop(struct isp6s_video_node *node)
{
	if (isp6s_node_is_cama(node)) {
		writel(0, node->regs + CAMA_REG_CTL_RAW_INT_EN);
		writel(0, node->regs + CAMA_REG_CTL_RAW_INT2_EN);
		writel(0, node->regs + CAMA_REG_CTL_RAW_INT5_EN);
		writel(readl(node->regs + CAMA_REG_TG_VF_CON) & ~BIT(0),
		       node->regs + CAMA_REG_TG_VF_CON);
		writel(readl(node->regs + CAMA_REG_TG_SEN_MODE) & ~ISP6S_TG_SEN_MODE_CMOS_EN,
		       node->regs + CAMA_REG_TG_SEN_MODE);
		writel(0, node->regs + CAMA_REG_CTL_DMA_EN);
		writel(0, node->regs + CAMA_REG_CTL_EN);
		if (node->irq_enabled) {
			disable_irq(node->irq);
			node->irq_enabled = false;
		}
		WRITE_ONCE(node->hw_active, false);
		cama_hw_reset(node->regs);
		return;
	}

	writel(0, node->regs + CAMSV_REG_INT_EN);
	writel(readl(node->regs + CAMSV_REG_TG_VF_CON) & ~BIT(0),
	       node->regs + CAMSV_REG_TG_VF_CON);
	writel(readl(node->regs + CAMSV_REG_TG_SEN_MODE) & ~ISP6S_TG_SEN_MODE_CMOS_EN,
	       node->regs + CAMSV_REG_TG_SEN_MODE);
	writel(0, node->regs + CAMSV_REG_MODULE_EN);
	(void)readl(node->regs + CAMSV_REG_INT_STATUS);
	if (node->irq_enabled) {
		disable_irq(node->irq);
		node->irq_enabled = false;
	}
	WRITE_ONCE(node->hw_active, false);
	camsv_hw_reset(node->regs);
}

static void isp6s_recovery_work(struct work_struct *work)
{
	struct isp6s_video_node *node = container_of(work, struct isp6s_video_node, recovery_work);
	u32 gen = READ_ONCE(node->recovery_gen);
	unsigned long flags;

	if (!READ_ONCE(node->streaming) || READ_ONCE(node->stream_gen) != gen)
		return;
	mutex_lock(&node->lock);
	if (!READ_ONCE(node->streaming) || node->stream_gen != gen) {
		mutex_unlock(&node->lock);
		return;
	}
	isp6s_configure_hw_stop(node);
	spin_lock_irqsave(&node->buf_lock, flags);
	if (node->next) {
		node->next->latched = false;
		node->next->sof_mono_ns = 0;
		list_add(&node->next->list, &node->pending);
		node->next = NULL;
	}
	if (node->active) {
		node->active->latched = false;
		node->active->sof_mono_ns = 0;
		list_add(&node->active->list, &node->pending);
		node->active = NULL;
	}
	node->consecutive_errors = 0;
	node->recovery_count++;
	spin_unlock_irqrestore(&node->buf_lock, flags);
	isp6s_configure_hw_start(node);
	mutex_unlock(&node->lock);
}

static int isp6s_route_seninf_locked(struct isp6s_video_node *node, bool enable)
{
	struct q100_isp6s *isp = node->isp;
	struct q100_seninf_route route = { };

	if (!isp->seninf_sd)
		return 0;

	route.target = isp6s_node_is_cama(node) ? Q100_SENINF_TARGET_CAMA_RAW
						: Q100_SENINF_TARGET_CAMSV_RAW;
	route.width = node->width;
	route.height = node->height;
	route.bpp = node->bpp;
	route.enable = enable;
	return v4l2_subdev_call(isp->seninf_sd, core, command,
				Q100_V4L2_CMD_SENINF_ROUTE, &route);
}

static int isp6s_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
			     unsigned int *nplanes, unsigned int sizes[],
			     struct device *alloc_devs[])
{
	struct isp6s_video_node *node = vb2_get_drv_priv(vq);

	if (*nbuffers < 3)
		*nbuffers = 3;
	if (*nplanes)
		return sizes[0] < node->sizeimage ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = node->sizeimage;
	return 0;
}

static int isp6s_buf_prepare(struct vb2_buffer *vb)
{
	struct isp6s_video_node *node = vb2_get_drv_priv(vb->vb2_queue);
	struct isp6s_buffer *buf = to_isp6s_buf(vb);

	if (vb2_plane_size(vb, 0) < node->sizeimage)
		return -EINVAL;
	buf->dma_addr = vb2_dma_contig_plane_dma_addr(vb, 0);
	buf->sof_mono_ns = 0;
	buf->latched = false;
	vb2_set_plane_payload(vb, 0, node->sizeimage);
	return 0;
}

static void isp6s_buf_queue(struct vb2_buffer *vb)
{
	struct isp6s_video_node *node = vb2_get_drv_priv(vb->vb2_queue);
	struct isp6s_buffer *buf = to_isp6s_buf(vb);
	unsigned long flags;

	spin_lock_irqsave(&node->buf_lock, flags);
	list_add_tail(&buf->list, &node->pending);
	spin_unlock_irqrestore(&node->buf_lock, flags);
}

static void isp6s_return_buffers(struct isp6s_video_node *node, enum vb2_buffer_state state)
{
	struct isp6s_buffer *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&node->buf_lock, flags);
	if (node->active) {
		vb2_buffer_done(&node->active->vb.vb2_buf, state);
		node->active = NULL;
	}
	if (node->next) {
		vb2_buffer_done(&node->next->vb.vb2_buf, state);
		node->next = NULL;
	}
	list_for_each_entry_safe(buf, tmp, &node->pending, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&node->buf_lock, flags);
}

static int isp6s_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct isp6s_video_node *node = vb2_get_drv_priv(vq);
	struct q100_isp6s *isp = node->isp;
	bool is_cama = isp6s_node_is_cama(node);
	unsigned long node_bit = BIT(node->kind);
	int ret;

	mutex_lock(&isp->stream_lock);
	if (isp->active_nodes) {
		mutex_unlock(&isp->stream_lock);
		ret = -EBUSY;
		goto err_bufs;
	}
	isp->active_nodes |= node_bit;
	mutex_unlock(&isp->stream_lock);

	ret = isp6s_power_get(isp, is_cama);
	if (ret)
		goto err_claim;

	node->sequence = 0;
	node->irq_count = 0;
	node->sof_count = 0;
	node->done_count = 0;
	node->error_count = 0;
	node->drop_count = 0;
	node->consecutive_errors = 0;
	node->last_int_status = 0;
	node->last_sof_mono_ns = 0;
	WRITE_ONCE(node->stream_gen, node->stream_gen + 1U);

	isp6s_configure_hw_start(node);
	WRITE_ONCE(node->streaming, true);

	mutex_lock(&isp->stream_lock);
	if (!isp->seninf_sd) {
		mutex_unlock(&isp->stream_lock);
		dev_err(isp->dev, "%s: cannot stream ON without bound SENINF subdev\n",
			node->vdev.name);
		ret = -ENODEV;
		goto err_hw;
	}
	ret = isp6s_route_seninf_locked(node, true);
	if (!ret) {
		ret = v4l2_subdev_call(isp->seninf_sd, video, s_stream, 1);
		if (ret)
			isp6s_route_seninf_locked(node, false);
	}
	mutex_unlock(&isp->stream_lock);
	if (ret)
		goto err_hw;

	dev_info(isp->dev, "%s streaming ON: %ux%u bpl=%u bpp=%u dma=0x%pad\n",
		 node->vdev.name, node->width, node->height, node->bytesperline,
		 node->bpp, &node->last_dma_addr);
	return 0;

err_hw:
	WRITE_ONCE(node->streaming, false);
	WRITE_ONCE(node->stream_gen, node->stream_gen + 1U);
	cancel_work(&node->recovery_work);
	isp6s_configure_hw_stop(node);
	isp6s_power_put(isp, is_cama);
err_claim:
	mutex_lock(&isp->stream_lock);
	isp->active_nodes &= ~node_bit;
	mutex_unlock(&isp->stream_lock);
err_bufs:
	isp6s_return_buffers(node, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void isp6s_stop_streaming(struct vb2_queue *vq)
{
	struct isp6s_video_node *node = vb2_get_drv_priv(vq);
	struct q100_isp6s *isp = node->isp;
	bool is_cama = isp6s_node_is_cama(node);

	WRITE_ONCE(node->streaming, false);
	WRITE_ONCE(node->stream_gen, node->stream_gen + 1U);
	cancel_work(&node->recovery_work);

	mutex_lock(&isp->stream_lock);
	if (isp->seninf_sd) {
		isp6s_route_seninf_locked(node, false);
		v4l2_subdev_call(isp->seninf_sd, video, s_stream, 0);
	}
	mutex_unlock(&isp->stream_lock);

	isp6s_configure_hw_stop(node);
	isp6s_return_buffers(node, VB2_BUF_STATE_ERROR);
	isp6s_power_put(isp, is_cama);

	mutex_lock(&isp->stream_lock);
	isp->active_nodes &= ~BIT(node->kind);
	mutex_unlock(&isp->stream_lock);

	dev_info(isp->dev, "%s streaming OFF: seq=%u irq=%u sof=%u done=%u err=%u drop=%u last_st=0x%08x\n",
		 node->vdev.name, node->sequence, node->irq_count, node->sof_count,
		 node->done_count, node->error_count, node->drop_count, node->last_int_status);
}

static const struct vb2_ops isp6s_vb2_ops = {
	.queue_setup = isp6s_queue_setup,
	.buf_prepare = isp6s_buf_prepare,
	.buf_queue = isp6s_buf_queue,
	.start_streaming = isp6s_start_streaming,
	.stop_streaming = isp6s_stop_streaming,
};

static int isp6s_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	struct isp6s_video_node *node = video_drvdata(file);

	strscpy(cap->driver, "q100-isp6s-v4l2", sizeof(cap->driver));
	strscpy(cap->card, node->vdev.name, sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info), "platform:%s", dev_name(node->isp->dev));
	return 0;
}

static int isp6s_enum_fmt_vid(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(isp6s_raw_formats))
		return -EINVAL;
	f->pixelformat = isp6s_raw_formats[f->index].fourcc;
	strscpy(f->description, isp6s_raw_formats[f->index].desc, sizeof(f->description));
	return 0;
}

static int isp6s_g_fmt_vid(struct file *file, void *priv, struct v4l2_format *f)
{
	struct isp6s_video_node *node = video_drvdata(file);

	f->fmt.pix.width = node->width;
	f->fmt.pix.height = node->height;
	f->fmt.pix.pixelformat = node->pixelformat;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = node->bytesperline;
	f->fmt.pix.sizeimage = node->sizeimage;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int isp6s_try_fmt_vid(struct file *file, void *priv, struct v4l2_format *f)
{
	struct isp6s_video_node *node = video_drvdata(file);
	const struct isp6s_fmt_info *info = isp6s_find_fmt(f->fmt.pix.pixelformat);
	u32 w = f->fmt.pix.width;
	u32 h = f->fmt.pix.height;
	u32 bpl;

	isp6s_snap_mode(isp6s_node_is_cama(node), &w, &h);
	bpl = ALIGN((w / 4U) * 5U, 16);

	f->fmt.pix.width = w;
	f->fmt.pix.height = h;
	f->fmt.pix.pixelformat = info->fourcc;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.bytesperline = bpl;
	f->fmt.pix.sizeimage = bpl * h;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_RAW;
	return 0;
}

static int isp6s_s_fmt_vid(struct file *file, void *priv, struct v4l2_format *f)
{
	struct isp6s_video_node *node = video_drvdata(file);
	const struct isp6s_fmt_info *info;

	if (vb2_is_busy(&node->queue))
		return -EBUSY;
	isp6s_try_fmt_vid(file, priv, f);
	info = isp6s_find_fmt(f->fmt.pix.pixelformat);
	node->pixelformat = info->fourcc;
	node->bpp = info->bpp;
	node->width = f->fmt.pix.width;
	node->height = f->fmt.pix.height;
	node->bytesperline = f->fmt.pix.bytesperline;
	node->sizeimage = f->fmt.pix.sizeimage;
	return 0;
}

static const struct v4l2_ioctl_ops isp6s_raw_ioctl_ops = {
	.vidioc_querycap = isp6s_querycap,
	.vidioc_enum_fmt_vid_cap = isp6s_enum_fmt_vid,
	.vidioc_g_fmt_vid_cap = isp6s_g_fmt_vid,
	.vidioc_try_fmt_vid_cap = isp6s_try_fmt_vid,
	.vidioc_s_fmt_vid_cap = isp6s_s_fmt_vid,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations isp6s_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.mmap = vb2_fop_mmap,
	.poll = vb2_fop_poll,
	.unlocked_ioctl = video_ioctl2,
};

static int isp6s_register_node(struct q100_isp6s *isp, struct isp6s_video_node *node,
			       const char *name, enum isp6s_node_kind kind,
			       void __iomem *regs, int irq)
{
	struct vb2_queue *q = &node->queue;
	struct video_device *vdev = &node->vdev;
	bool is_cama = (kind == ISP6S_NODE_CAMA_RAW);
	irq_handler_t handler = is_cama ? cama_irq_handler : camsv_irq_handler;
	int ret;

	node->isp = isp;
	node->kind = kind;
	node->regs = regs;
	node->irq = irq;
	mutex_init(&node->lock);
	spin_lock_init(&node->buf_lock);
	INIT_LIST_HEAD(&node->pending);
	INIT_WORK(&node->recovery_work, isp6s_recovery_work);

	node->pixelformat = V4L2_PIX_FMT_MTISP_SRGGB10;
	node->bpp = 10;
	node->width = is_cama ? ISP6S_CAMA_DEFAULT_WIDTH : ISP6S_DEFAULT_WIDTH;
	node->height = is_cama ? ISP6S_CAMA_DEFAULT_HEIGHT : ISP6S_DEFAULT_HEIGHT;
	node->bytesperline = ALIGN((node->width / 4U) * 5U, 16);
	node->sizeimage = node->bytesperline * node->height;

	ret = request_irq(irq, handler, IRQF_NO_AUTOEN, name, node);
	if (ret)
		return ret;
	node->irq_requested = true;
	node->irq_enabled = false;

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_DMABUF;
	q->drv_priv = node;
	q->buf_struct_size = sizeof(struct isp6s_buffer);
	q->ops = &isp6s_vb2_ops;
	q->mem_ops = &vb2_dma_contig_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_SOE;
	q->min_queued_buffers = 2;
	q->lock = &node->lock;
	q->dev = isp->dev;

	ret = vb2_queue_init(q);
	if (ret)
		goto err_irq;

	node->pad.flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&vdev->entity, 1, &node->pad);
	if (ret)
		goto err_irq;

	strscpy(vdev->name, name, sizeof(vdev->name));
	vdev->v4l2_dev = &isp->v4l2_dev;
	vdev->queue = q;
	vdev->fops = &isp6s_fops;
	vdev->ioctl_ops = &isp6s_raw_ioctl_ops;
	vdev->release = video_device_release_empty;
	vdev->lock = &node->lock;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
	video_set_drvdata(vdev, node);

	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_entity;

	node->registered = true;
	return 0;

err_entity:
	media_entity_cleanup(&vdev->entity);
err_irq:
	free_irq(node->irq, node);
	node->irq_requested = false;
	return ret;
}

static void isp6s_unregister_node(struct isp6s_video_node *node)
{
	if (!node->registered)
		return;
	vb2_video_unregister_device(&node->vdev);
	cancel_work_sync(&node->recovery_work);
	if (node->irq_requested) {
		free_irq(node->irq, node);
		node->irq_requested = false;
		node->irq_enabled = false;
	}
	media_entity_cleanup(&node->vdev.entity);
	node->registered = false;
}

static int isp6s_async_bound(struct v4l2_async_notifier *notifier,
			     struct v4l2_subdev *sd, struct v4l2_async_connection *asc)
{
	struct q100_isp6s *isp = container_of(notifier, struct q100_isp6s, notifier);
	int ret;

	if (sd->entity.function != MEDIA_ENT_F_VID_IF_BRIDGE)
		return 0;

	mutex_lock(&isp->stream_lock);
	isp->seninf_sd = sd;
	mutex_unlock(&isp->stream_lock);

	ret = media_create_pad_link(&sd->entity, SENINF_PAD_SRC_RAW,
				    &isp->raw_node.vdev.entity, 0,
				    MEDIA_LNK_FL_ENABLED);
	if (ret)
		return ret;
	if (isp->cama_node.registered) {
		ret = media_create_pad_link(&sd->entity, SENINF_PAD_SRC_CAM_A,
					    &isp->cama_node.vdev.entity, 0, 0);
		if (ret)
			return ret;
	}
	return 0;
}

static void isp6s_async_unbind(struct v4l2_async_notifier *notifier,
			       struct v4l2_subdev *sd, struct v4l2_async_connection *asc)
{
	struct q100_isp6s *isp = container_of(notifier, struct q100_isp6s, notifier);

	mutex_lock(&isp->stream_lock);
	if (isp->seninf_sd == sd)
		isp->seninf_sd = NULL;
	mutex_unlock(&isp->stream_lock);
}

static int isp6s_async_complete(struct v4l2_async_notifier *notifier)
{
	struct q100_isp6s *isp = container_of(notifier, struct q100_isp6s, notifier);

	return v4l2_device_register_subdev_nodes(&isp->v4l2_dev);
}

static const struct v4l2_async_notifier_operations isp6s_async_ops = {
	.bound = isp6s_async_bound,
	.unbind = isp6s_async_unbind,
	.complete = isp6s_async_complete,
};

static ssize_t cam_stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_isp6s *isp = dev_get_drvdata(dev);
	struct isp6s_video_node *r = &isp->raw_node;

	return sysfs_emit(buf,
			  "camsv: seq=%u irq=%u sof=%u done=%u err=%u drop=%u rec=%u last_st=0x%08x dma=0x%pad\n",
			  r->sequence, r->irq_count, r->sof_count, r->done_count,
			  r->error_count, r->drop_count, r->recovery_count,
			  r->last_int_status, &r->last_dma_addr);
}
static DEVICE_ATTR_RO(cam_stats);

static int isp6s_init_clocks(struct q100_isp6s *isp)
{
	int i, ret;

	isp->num_camsv_clks = ARRAY_SIZE(isp6s_camsv_clk_names);
	isp->camsv_clks = devm_kcalloc(isp->dev, isp->num_camsv_clks,
				       sizeof(*isp->camsv_clks), GFP_KERNEL);
	if (!isp->camsv_clks)
		return -ENOMEM;
	for (i = 0; i < isp->num_camsv_clks; i++)
		isp->camsv_clks[i].id = isp6s_camsv_clk_names[i];
	ret = devm_clk_bulk_get_optional(isp->dev, isp->num_camsv_clks, isp->camsv_clks);
	if (ret)
		return ret;

	isp->num_cama_clks = ARRAY_SIZE(isp6s_cama_clk_names);
	isp->cama_clks = devm_kcalloc(isp->dev, isp->num_cama_clks,
				      sizeof(*isp->cama_clks), GFP_KERNEL);
	if (!isp->cama_clks)
		return -ENOMEM;
	for (i = 0; i < isp->num_cama_clks; i++)
		isp->cama_clks[i].id = isp6s_cama_clk_names[i];
	return devm_clk_bulk_get_optional(isp->dev, isp->num_cama_clks, isp->cama_clks);
}

static int isp6s_parse_one_larb(struct device *dev, const char *prop, int index,
				struct device **out_smi_dev, void __iomem **out_regs)
{
	struct device_node *larb_np, *smi_np;
	struct platform_device *smi_pdev;
	struct resource res;

	larb_np = of_parse_phandle(dev->of_node, prop, index);
	if (!larb_np)
		return 0;

	if (of_address_to_resource(larb_np, 0, &res) == 0) {
		*out_regs = devm_ioremap(dev, res.start, resource_size(&res));
		if (!*out_regs) {
			of_node_put(larb_np);
			return -ENOMEM;
		}
	}

	smi_np = of_parse_phandle(larb_np, "mediatek,smi", 0);
	of_node_put(larb_np);
	if (!smi_np)
		return 0;

	smi_pdev = of_find_device_by_node(smi_np);
	of_node_put(smi_np);
	if (!smi_pdev)
		return -EPROBE_DEFER;
	if (!dev_get_drvdata(&smi_pdev->dev)) {
		put_device(&smi_pdev->dev);
		return -EPROBE_DEFER;
	}
	*out_smi_dev = &smi_pdev->dev;
	return 0;
}

static void isp6s_put_larbs(struct q100_isp6s *isp)
{
	if (isp->smi_disp_dev) {
		put_device(isp->smi_disp_dev);
		isp->smi_disp_dev = NULL;
	}
	if (isp->smi_cam1_dev) {
		put_device(isp->smi_cam1_dev);
		isp->smi_cam1_dev = NULL;
	}
	if (isp->smi_cam0_dev) {
		put_device(isp->smi_cam0_dev);
		isp->smi_cam0_dev = NULL;
	}
}

static int isp6s_parse_larbs(struct q100_isp6s *isp)
{
	struct device_node *disp_np;
	struct platform_device *disp_pdev;
	int ret;

	ret = isp6s_parse_one_larb(isp->dev, "mediatek,larbs", 0,
				   &isp->smi_cam0_dev, &isp->larb13_regs);
	if (ret)
		return ret;
	ret = isp6s_parse_one_larb(isp->dev, "mediatek,larbs", 1,
				   &isp->smi_cam1_dev, &isp->larb16_regs);
	if (ret) {
		isp6s_put_larbs(isp);
		return ret;
	}

	/* Keep smi_common_disp active so display ovl0 never loses SMI clocks on camera stop */
	if (isp->smi_cam0_dev) {
		disp_np = of_parse_phandle(isp->smi_cam0_dev->of_node, "mediatek,smi", 0);
		if (disp_np) {
			disp_pdev = of_find_device_by_node(disp_np);
			of_node_put(disp_np);
			if (disp_pdev) {
				isp->smi_disp_dev = &disp_pdev->dev;
				pm_runtime_forbid(isp->smi_disp_dev);
			}
		}
	}
	return 0;
}

static int isp6s_attach_power_domains(struct q100_isp6s *isp)
{
	int pd_count;

	pd_count = of_count_phandle_with_args(isp->dev->of_node, "power-domains",
					      "#power-domain-cells");
	if (pd_count <= 1) {
		pm_runtime_enable(isp->dev);
		return 0;
	}

	isp->pd_cam = dev_pm_domain_attach_by_name(isp->dev, "cam");
	if (IS_ERR_OR_NULL(isp->pd_cam)) {
		int ret = isp->pd_cam ? PTR_ERR(isp->pd_cam) : -ENODEV;
		isp->pd_cam = NULL;
		return ret;
	}
	isp->pd_cama = dev_pm_domain_attach_by_name(isp->dev, "cam_rawa");
	if (IS_ERR_OR_NULL(isp->pd_cama)) {
		int ret = isp->pd_cama ? PTR_ERR(isp->pd_cama) : -ENODEV;
		isp->pd_cama = NULL;
		dev_pm_domain_detach(isp->pd_cam, true);
		isp->pd_cam = NULL;
		return ret;
	}
	isp->multi_pd = true;
	return 0;
}

static void isp6s_detach_power_domains(struct q100_isp6s *isp)
{
	if (isp->multi_pd) {
		if (isp->pd_cama)
			dev_pm_domain_detach(isp->pd_cama, true);
		if (isp->pd_cam)
			dev_pm_domain_detach(isp->pd_cam, true);
		isp->pd_cama = NULL;
		isp->pd_cam = NULL;
		isp->multi_pd = false;
	} else {
		pm_runtime_disable(isp->dev);
	}
}

static int q100_isp6s_probe(struct platform_device *pdev)
{
	struct q100_isp6s *isp;
	struct fwnode_handle *ep;
	struct v4l2_async_connection *asc;
	void __iomem *camsv2_regs, *cama_regs = NULL;
	int camsv2_irq, cama_irq;
	int ret;

	isp = devm_kzalloc(&pdev->dev, sizeof(*isp), GFP_KERNEL);
	if (!isp)
		return -ENOMEM;

	isp->dev = &pdev->dev;
	mutex_init(&isp->stream_lock);
	platform_set_drvdata(pdev, isp);

	/* 32-bit DMA mask so vb2_dma_contig allocates inside 32-bit physical CMA */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	camsv2_regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(camsv2_regs))
		return PTR_ERR(camsv2_regs);

	if (platform_get_resource(pdev, IORESOURCE_MEM, 2)) {
		cama_regs = devm_platform_ioremap_resource(pdev, 2);
		if (IS_ERR(cama_regs))
			return PTR_ERR(cama_regs);
	}

	camsv2_irq = platform_get_irq(pdev, 0);
	if (camsv2_irq < 0)
		return camsv2_irq;
	cama_irq = platform_get_irq_optional(pdev, 2);

	ret = isp6s_init_clocks(isp);
	if (ret)
		return ret;

	ret = isp6s_parse_larbs(isp);
	if (ret)
		return ret;

	ret = isp6s_attach_power_domains(isp);
	if (ret)
		goto err_larbs;

	strscpy(isp->mdev.model, "q100-isp6s-v4l2", sizeof(isp->mdev.model));
	isp->mdev.dev = &pdev->dev;
	media_device_init(&isp->mdev);
	isp->v4l2_dev.mdev = &isp->mdev;

	ret = v4l2_device_register(&pdev->dev, &isp->v4l2_dev);
	if (ret)
		goto err_mdev;

	ret = isp6s_register_node(isp, &isp->raw_node, "q100-camsv-raw",
				  ISP6S_NODE_CAMSV_RAW, camsv2_regs, camsv2_irq);
	if (ret)
		goto err_v4l2;

	if (cama_regs && cama_irq >= 0) {
		ret = isp6s_register_node(isp, &isp->cama_node, "q100-cam-raw-a",
					  ISP6S_NODE_CAMA_RAW, cama_regs, cama_irq);
		if (ret)
			goto err_raw;
	}

	v4l2_async_nf_init(&isp->notifier, &isp->v4l2_dev);
	ep = fwnode_graph_get_endpoint_by_id(dev_fwnode(&pdev->dev), 0, 0, 0);
	if (ep) {
		asc = v4l2_async_nf_add_fwnode_remote(&isp->notifier, ep,
						      struct v4l2_async_connection);
		fwnode_handle_put(ep);
		if (IS_ERR(asc)) {
			ret = PTR_ERR(asc);
			goto err_nf;
		}
	}

	isp->notifier.ops = &isp6s_async_ops;
	ret = v4l2_async_nf_register(&isp->notifier);
	if (ret)
		goto err_nf;

	ret = media_device_register(&isp->mdev);
	if (ret)
		goto err_nf_reg;

	ret = device_create_file(&pdev->dev, &dev_attr_cam_stats);
	if (ret)
		goto err_mdev_reg;

	dev_info(&pdev->dev, "MT6789 ISP6s V4L2 ready (camsv2_irq=%d, cama_irq=%d)\n",
		 camsv2_irq, cama_irq);
	return 0;

err_mdev_reg:
	media_device_unregister(&isp->mdev);
err_nf_reg:
	v4l2_async_nf_unregister(&isp->notifier);
err_nf:
	v4l2_async_nf_cleanup(&isp->notifier);
	isp6s_unregister_node(&isp->cama_node);
err_raw:
	isp6s_unregister_node(&isp->raw_node);
err_v4l2:
	v4l2_device_unregister(&isp->v4l2_dev);
err_mdev:
	media_device_cleanup(&isp->mdev);
	isp6s_detach_power_domains(isp);
err_larbs:
	isp6s_put_larbs(isp);
	return ret;
}

static void q100_isp6s_remove(struct platform_device *pdev)
{
	struct q100_isp6s *isp = platform_get_drvdata(pdev);

	device_remove_file(&pdev->dev, &dev_attr_cam_stats);
	media_device_unregister(&isp->mdev);
	v4l2_async_nf_unregister(&isp->notifier);
	v4l2_async_nf_cleanup(&isp->notifier);
	isp6s_unregister_node(&isp->cama_node);
	isp6s_unregister_node(&isp->raw_node);
	v4l2_device_unregister(&isp->v4l2_dev);
	media_device_cleanup(&isp->mdev);
	isp6s_detach_power_domains(isp);
	isp6s_put_larbs(isp);
}

static const struct of_device_id q100_isp6s_of_match[] = {
	{ .compatible = "mediatek,mt6789-isp6s-v4l2" },
	{ }
};
MODULE_DEVICE_TABLE(of, q100_isp6s_of_match);

static struct platform_driver q100_isp6s_driver = {
	.driver = {
		.name = "q100-isp6s-v4l2",
		.of_match_table = q100_isp6s_of_match,
	},
	.probe = q100_isp6s_probe,
	.remove = q100_isp6s_remove,
};
module_platform_driver(q100_isp6s_driver);

MODULE_DESCRIPTION("MediaTek MT6789 ISP6s CAMSV/CAM_A V4L2 RAW Capture Driver (UNIWA Q100)");
MODULE_LICENSE("GPL");
