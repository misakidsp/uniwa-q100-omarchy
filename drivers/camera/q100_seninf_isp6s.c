// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6789 ISP6s SENINF + MIPI_RX_ANA CSI-2 Receiver Subdevice (UNIWA Q100)
 *
 * Supports 3 camera sink pads (cam0 Rear Main, cam1 Front, cam2 Rear Aux) with
 * runtime sysfs switching (active_cam, csi_port, src_port, lanes) and live
 * CSI-2 packet/CRC/MUX telemetry for bring-up and multi-camera operation.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "q100_cam_v4l2.h"

#define SENINF_MUX_CAMA_DEFAULT		0
#define SENINF_MUX_CAMSV2_DEFAULT	5
#define SENINF_MUX_CAMSV3_DEFAULT	6
#define SENINF_MAX_CAM_MUX		13
#define SENINF_MAX_SRC_PORT		6
#define SENINF_ANA_MAX_PORT		3
#define SENINF_DPHY_SETTLE_DEF		0x1cU
#define SENINF_DPHY_4LANE_SEL		0x80403102U
#define SENINF_DPHY_2LANE_SEL		0x80403102U
#define SENINF_DPHY_1LANE_SEL		0x80403102U
#define SENINF_DPHY_4LANE_EN		0x00000f01U
#define SENINF_DPHY_2LANE_EN		0x00000301U
#define SENINF_DPHY_1LANE_EN		0x00000101U
#define SENINF_ANA_LANE_PWR_MASK	0x003f0000U

struct seninf_async_conn {
	struct v4l2_async_connection asc;
	u32 sink_pad;
};

struct seninf_cam_slot {
	struct v4l2_subdev *sd;
	u32 csi_port;
	u32 src_port;
	u32 num_lanes;
};

struct q100_seninf {
	struct device *dev;
	void __iomem *base;
	void __iomem *ana_base;
	struct clk_bulk_data *clks;
	int num_clks;
	struct v4l2_subdev sd;
	struct v4l2_async_notifier notifier;
	struct media_pad pads[SENINF_PAD_MAX];
	struct mutex lock;

	struct seninf_cam_slot slots[SENINF_NUM_SINKS];
	u32 active_cam;

	unsigned int stream_count;
	bool phy_powered;
	u32 csi_port;
	u32 src_port;
	u32 num_lanes;
	u32 dphy_settle;
	u32 dphy_lane_sel;
	u32 cama_mux_id;
	u32 raw_mux_id;
	u32 pdaf_mux_id;
	bool route_raw;
	bool route_pdaf;
	bool route_cama;
	u32 raw_w;
	u32 raw_h;
	u32 raw_bpp;
	u32 pdaf_w;
	u32 pdaf_h;
	u32 cama_w;
	u32 cama_h;
};

static inline struct q100_seninf *to_seninf(struct v4l2_subdev *sd)
{
	return container_of(sd, struct q100_seninf, sd);
}

static inline void __iomem *seninf_port_base(struct q100_seninf *seninf)
{
	return seninf->base + seninf->src_port * SENINF_PORT_STRIDE;
}

static void seninf_phy_power_ctrl(struct q100_seninf *seninf, bool enable)
{
	u32 ana_port = min_t(u32, seninf->csi_port, SENINF_ANA_MAX_PORT);
	void __iomem *csi_a;
	void __iomem *csi_b;
	void __iomem *dphy;
	void __iomem *phys[2];
	u32 val, settle, lane_sel, lane_en;
	int i;

	if (!seninf->ana_base)
		return;

	csi_a = seninf->ana_base + ana_port * MIPI_RX_ANA_PORT_STRIDE + MIPI_RX_ANA_CSI_A_OFF;
	csi_b = seninf->ana_base + ana_port * MIPI_RX_ANA_PORT_STRIDE + MIPI_RX_ANA_CSI_B_OFF;
	dphy = seninf->ana_base + ana_port * MIPI_RX_ANA_PORT_STRIDE + MIPI_RX_ANA_DPHY_OFF;
	phys[0] = csi_a;
	phys[1] = csi_b;

	for (i = 0; i < 2; i++) {
		val = readl(phys[i] + MIPI_RX_ANA20_CSI);
		val &= ~SENINF_ANA_LANE_PWR_MASK;
		writel(val, phys[i] + MIPI_RX_ANA20_CSI);

		val = readl(phys[i] + MIPI_RX_ANA00_CSI);
		val &= ~(BIT(0) | BIT(1));
		writel(val, phys[i] + MIPI_RX_ANA00_CSI);
	}
	usleep_range(200, 250);

	if (!enable) {
		val = readl(dphy + MIPI_RX_DPHY_LANE_EN);
		val &= ~SENINF_DPHY_4LANE_EN;
		writel(val, dphy + MIPI_RX_DPHY_LANE_EN);
		seninf->phy_powered = false;
		return;
	}

	for (i = 0; i < 2; i++) {
		val = readl(phys[i] + MIPI_RX_ANA00_CSI) | BIT(0);
		writel(val, phys[i] + MIPI_RX_ANA00_CSI);
	}
	usleep_range(30, 50);

	for (i = 0; i < 2; i++) {
		val = readl(phys[i] + MIPI_RX_ANA00_CSI) | BIT(1);
		writel(val, phys[i] + MIPI_RX_ANA00_CSI);
	}
	usleep_range(1, 5);

	for (i = 0; i < 2; i++) {
		val = readl(phys[i] + MIPI_RX_ANA20_CSI) | SENINF_ANA_LANE_PWR_MASK;
		writel(val, phys[i] + MIPI_RX_ANA20_CSI);
	}
	usleep_range(1, 5);

	for (i = 0; i < 2; i++) {
		writel((readl(phys[i] + MIPI_RX_ANA04_CSI) & ~0x00070f77U) | 0x00020844U,
		       phys[i] + MIPI_RX_ANA04_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA08_CSI) & ~0x77031f1fU) | 0x44001010U,
		       phys[i] + MIPI_RX_ANA08_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA0C_CSI) & ~0x1f1fU) | 0x1010U,
		       phys[i] + MIPI_RX_ANA0C_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA10_CSI) & ~0x1f1fU) | 0x1010U,
		       phys[i] + MIPI_RX_ANA10_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA14_CSI) & ~0xff7fU) | 0x0077U,
		       phys[i] + MIPI_RX_ANA14_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA18_CSI) & ~0x3f00003fU) | 0x09U,
		       phys[i] + MIPI_RX_ANA18_CSI);
		writel(readl(phys[i] + MIPI_RX_ANA1C_CSI) & ~0x3f000000U,
		       phys[i] + MIPI_RX_ANA1C_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA24_CSI) & 0x0000ffffU) | 0x30030000U,
		       phys[i] + MIPI_RX_ANA24_CSI);
		writel((readl(phys[i] + MIPI_RX_ANA_F0_CSI) & ~0x30000U) | 0x20000U,
		       phys[i] + MIPI_RX_ANA_F0_CSI);
		writel(readl(phys[i] + MIPI_RX_ANA00_CSI) & ~(BIT(21) | BIT(22)),
		       phys[i] + MIPI_RX_ANA00_CSI);
	}

	val = readl(csi_a + MIPI_RX_ANA00_CSI);
	val &= ~(BIT(20) | 0x7000U);
	val |= 0x4700U;
	writel(val, csi_a + MIPI_RX_ANA00_CSI);

	val = readl(csi_b + MIPI_RX_ANA00_CSI);
	val &= ~(BIT(20) | 0x7000U);
	val |= 0x0700U;
	writel(val, csi_b + MIPI_RX_ANA00_CSI);

	writel((readl(csi_a + MIPI_RX_ANA14_CSI) & ~0xff7fU) | 0x0047U,
	       csi_a + MIPI_RX_ANA14_CSI);
	writel((readl(csi_b + MIPI_RX_ANA14_CSI) & ~0xff7fU) | 0x0047U,
	       csi_b + MIPI_RX_ANA14_CSI);

	writel(readl(dphy + MIPI_RX_DPHY_TRAIL_0) & ~0x00ff0000U,
	       dphy + MIPI_RX_DPHY_TRAIL_0);
	writel(readl(dphy + MIPI_RX_DPHY_TRAIL_1) & ~0x00ff0000U,
	       dphy + MIPI_RX_DPHY_TRAIL_1);

	settle = ((seninf->dphy_settle & 0xffU) << 16) | 0x1702U;
	writel((readl(dphy + MIPI_RX_DPHY_SETTLE_0) & ~0x00ffffffU) | settle,
	       dphy + MIPI_RX_DPHY_SETTLE_0);
	writel((readl(dphy + MIPI_RX_DPHY_SETTLE_1) & ~0x00ffffffU) | settle,
	       dphy + MIPI_RX_DPHY_SETTLE_1);
	writel((readl(dphy + MIPI_RX_DPHY_SETTLE_2) & ~0x00ffffffU) | settle,
	       dphy + MIPI_RX_DPHY_SETTLE_2);
	writel((readl(dphy + MIPI_RX_DPHY_SETTLE_3) & ~0x00ffffffU) | settle,
	       dphy + MIPI_RX_DPHY_SETTLE_3);

	if (seninf->num_lanes <= 1) {
		lane_sel = seninf->dphy_lane_sel ? seninf->dphy_lane_sel : SENINF_DPHY_1LANE_SEL;
		lane_en = SENINF_DPHY_1LANE_EN;
	} else if (seninf->num_lanes == 2) {
		lane_sel = seninf->dphy_lane_sel ? seninf->dphy_lane_sel : SENINF_DPHY_2LANE_SEL;
		lane_en = SENINF_DPHY_2LANE_EN;
	} else {
		lane_sel = seninf->dphy_lane_sel ? seninf->dphy_lane_sel : SENINF_DPHY_4LANE_SEL;
		lane_en = SENINF_DPHY_4LANE_EN;
	}

	val = readl(dphy + MIPI_RX_DPHY_LANE_SEL);
	val = (val & ~0x80777707U) | lane_sel;
	writel(val, dphy + MIPI_RX_DPHY_LANE_SEL);
	val = readl(dphy + MIPI_RX_DPHY_LANE_EN);
	val &= ~(BIT(1) | SENINF_DPHY_4LANE_EN);
	val |= lane_en;
	writel(val, dphy + MIPI_RX_DPHY_LANE_EN);
	writel(readl(dphy + MIPI_RX_DPHY_LANE_SEL) | BIT(31),
	       dphy + MIPI_RX_DPHY_LANE_SEL);
	seninf->phy_powered = true;
}

static void seninf_set_top_mux(struct q100_seninf *seninf, u32 mux_id, u32 seninf_idx)
{
	u32 reg_off = (mux_id < 4U) ? SENINF_TOP_MUX_CTRL_0 : SENINF_TOP_MUX_CTRL_1;
	u32 shift = (mux_id % 4U) * 8U;
	u32 val;

	if (mux_id >= 8U)
		return;
	val = readl(seninf->base + reg_off);
	val &= ~(0x0fU << shift);
	val |= (seninf_idx & 0x0fU) << shift;
	writel(val, seninf->base + reg_off);
}

static void seninf_program_cam_mux(struct q100_seninf *seninf, u32 cam_mux,
				   u32 src_mux, u32 vc, u32 dt,
				   u32 width, u32 height, bool enable)
{
	u32 ctrl_off = SENINF_CAM_MUX_CTRL_0 + 4U * (cam_mux / 4U);
	u32 shift = (cam_mux % 4U) * 8U;
	u32 ctrl_val, opt_val, en_val;

	if (cam_mux >= SENINF_MAX_CAM_MUX)
		return;

	ctrl_val = readl(seninf->base + ctrl_off);
	ctrl_val &= ~(0x0fU << shift);
	ctrl_val |= (enable ? (src_mux & 0x0fU) : 0x0fU) << shift;
	writel(ctrl_val, seninf->base + ctrl_off);

	if (enable) {
		opt_val = BIT(0) | BIT(1) | ((vc & 0x1fU) << 8) | ((dt & 0x3fU) << 16);
		writel(opt_val, seninf->base + SENINF_CAM_MUX0_OPT + cam_mux * 4U);
		if (width && height) {
			writel((width & 0xffffU) | ((height & 0xffffU) << 16),
			       seninf->base + SENINF_CAM_MUX0_CHK_CTL_1 + cam_mux * 0x10U);
			writel(BIT(0), seninf->base + SENINF_CAM_MUX0_CHK_CTL_0 + cam_mux * 0x10U);
		} else {
			writel(0, seninf->base + SENINF_CAM_MUX0_CHK_CTL_0 + cam_mux * 0x10U);
		}
		writel(0x3U << (cam_mux * 2U), seninf->base + SENINF_CAM_MUX_IRQ_STATUS);
		en_val = readl(seninf->base + SENINF_CAM_MUX_EN) | BIT(cam_mux);
		writel(en_val, seninf->base + SENINF_CAM_MUX_EN);
	} else {
		en_val = readl(seninf->base + SENINF_CAM_MUX_EN) & ~BIT(cam_mux);
		writel(en_val, seninf->base + SENINF_CAM_MUX_EN);
		writel(0, seninf->base + SENINF_CAM_MUX0_OPT + cam_mux * 4U);
		writel(0, seninf->base + SENINF_CAM_MUX0_CHK_CTL_0 + cam_mux * 0x10U);
	}
}

static struct v4l2_subdev *seninf_get_active_src_locked(struct q100_seninf *seninf)
{
	struct seninf_cam_slot *slot;
	struct media_pad *remote_pad;
	u32 idx = seninf->active_cam;

	if (idx < SENINF_NUM_SINKS) {
		slot = &seninf->slots[idx];
		if (slot->sd)
			return slot->sd;
		remote_pad = media_pad_remote_pad_first(&seninf->pads[idx]);
		if (remote_pad)
			return media_entity_to_v4l2_subdev(remote_pad->entity);
	}
	return NULL;
}

static void seninf_apply_routes_locked(struct q100_seninf *seninf)
{
	void __iomem *pbase = seninf_port_base(seninf);
	u32 raw_vc = 0;
	u32 raw_dt = (seninf->raw_bpp == 8) ? Q100_CSI2_DT_RAW8 : Q100_CSI2_DT_RAW10;
	u32 lane_mask;
	u32 val;

	val = readl(seninf->base + SENINF_TOP_PHY_CTL_CSI0 + seninf->csi_port * 4U);
	val = (val & ~0x303U) | BIT(0);
	writel(val, seninf->base + SENINF_TOP_PHY_CTL_CSI0 + seninf->csi_port * 4U);

	if (!seninf->phy_powered)
		seninf_phy_power_ctrl(seninf, true);

	writel(0xffffffffU, pbase + SENINF_CRC_ECC_ERR);
	writel(0xffffffffU, seninf->base + SENINF_REG_MUX_IRQ_STATUS);
	writel(0xffffffffU, seninf->base + SENINF_CAM_MUX_IRQ_STATUS);

	writel(readl(pbase + SENINF_REG_CSI2_DGB_CTRL) | BIT(17),
	       pbase + SENINF_REG_CSI2_DGB_CTRL);
	writel(readl(pbase + SENINF_REG_CSI2_RESYNC_CTRL) | BIT(8),
	       pbase + SENINF_REG_CSI2_RESYNC_CTRL);
	writel(readl(pbase + SENINF_REG_CSI2_OPT) & ~BIT(0), pbase + SENINF_REG_CSI2_OPT);
	writel(readl(pbase + SENINF_REG_CSI2_HDR_MODE_0) & ~0x7ffU,
	       pbase + SENINF_REG_CSI2_HDR_MODE_0);

	lane_mask = (seninf->num_lanes <= 1) ? 0x01U :
		    (seninf->num_lanes == 2) ? 0x03U : 0x0fU;
	writel(lane_mask, pbase + SENINF_REG_CSI2_EN);

	val = BIT(0) | BIT(4) | ((raw_vc & 0x03U) << 8) | ((raw_dt & 0x3fU) << 16);
	writel(val, pbase + SENINF_REG_CSI2_S0_DI_CTRL);
	writel(readl(pbase + SENINF_REG_CSI2_S0_CH_CTRL) | BIT(8),
	       pbase + SENINF_REG_CSI2_S0_CH_CTRL);
	writel(0, pbase + SENINF_REG_CSI2_S1_DI_CTRL);
	writel(readl(pbase + SENINF_REG_CSI2_S1_CH_CTRL) & ~BIT(9),
	       pbase + SENINF_REG_CSI2_S1_CH_CTRL);

	writel(readl(pbase + SENINF_REG_CSI2_CTRL) | BIT(0), pbase + SENINF_REG_CSI2_CTRL);
	writel(readl(pbase + SENINF_REG_CTRL) | BIT(0), pbase + SENINF_REG_CTRL);

	seninf_set_top_mux(seninf, 0U, seninf->src_port);
	val = (readl(seninf->base + SENINF_REG_MUX_CTRL_1) & ~0x30fU) | 0x108U;
	writel(val, seninf->base + SENINF_REG_MUX_CTRL_1);
	writel(readl(seninf->base + SENINF_REG_MUX_CTRL_2) & ~0x30000U,
	       seninf->base + SENINF_REG_MUX_CTRL_2);
	val = readl(seninf->base + SENINF_REG_MUX_CTRL_0);
	writel(val | 0x6U, seninf->base + SENINF_REG_MUX_CTRL_0);
	writel((val & ~0x6U) | BIT(0), seninf->base + SENINF_REG_MUX_CTRL_0);

	writel(readl(seninf->base + SENINF_REG_MUX1_CTRL_0) & ~BIT(0),
	       seninf->base + SENINF_REG_MUX1_CTRL_0);

	if (seninf->route_cama) {
		seninf_program_cam_mux(seninf, seninf->raw_mux_id, 0U, 0, 0, 0, 0, false);
		seninf_program_cam_mux(seninf, seninf->pdaf_mux_id, 0U, 0, 0, 0, 0, false);
		seninf_program_cam_mux(seninf, seninf->cama_mux_id, 0U,
				       raw_vc, raw_dt, seninf->cama_w, seninf->cama_h, true);
		return;
	}

	seninf_program_cam_mux(seninf, seninf->cama_mux_id, 0U, 0, 0, 0, 0, false);
	if (seninf->route_raw) {
		seninf_program_cam_mux(seninf, seninf->raw_mux_id, 0U,
				       raw_vc, raw_dt, seninf->raw_w, seninf->raw_h, true);
	} else {
		seninf_program_cam_mux(seninf, seninf->raw_mux_id, 0U, 0, 0, 0, 0, false);
	}
	seninf_program_cam_mux(seninf, seninf->pdaf_mux_id, 0U, 0, 0, 0, 0, false);
}

static void seninf_disable_hw_locked(struct q100_seninf *seninf)
{
	void __iomem *pbase = seninf_port_base(seninf);

	seninf_program_cam_mux(seninf, seninf->cama_mux_id, 0U, 0, 0, 0, 0, false);
	seninf_program_cam_mux(seninf, seninf->raw_mux_id, 0U, 0, 0, 0, 0, false);
	seninf_program_cam_mux(seninf, seninf->pdaf_mux_id, 0U, 0, 0, 0, 0, false);
	writel(readl(seninf->base + SENINF_REG_MUX_CTRL_0) & ~BIT(0),
	       seninf->base + SENINF_REG_MUX_CTRL_0);
	writel(readl(seninf->base + SENINF_REG_MUX1_CTRL_0) & ~BIT(0),
	       seninf->base + SENINF_REG_MUX1_CTRL_0);
	writel(0, pbase + SENINF_REG_CSI2_S0_DI_CTRL);
	writel(0, pbase + SENINF_REG_CSI2_S1_DI_CTRL);
	writel(0, pbase + SENINF_REG_CSI2_EN);
	writel(readl(pbase + SENINF_REG_CSI2_CTRL) & ~BIT(0), pbase + SENINF_REG_CSI2_CTRL);
	writel(readl(pbase + SENINF_REG_CTRL) & ~BIT(0), pbase + SENINF_REG_CTRL);
	seninf_phy_power_ctrl(seninf, false);
}

static long seninf_command(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct q100_seninf *seninf = to_seninf(sd);
	const struct q100_seninf_route *route = arg;

	if (cmd != Q100_V4L2_CMD_SENINF_ROUTE || !route)
		return -ENOTTY;

	mutex_lock(&seninf->lock);
	switch (route->target) {
	case Q100_SENINF_TARGET_CAMSV_RAW:
		seninf->route_raw = route->enable;
		seninf->raw_w = route->width;
		seninf->raw_h = route->height;
		seninf->raw_bpp = route->bpp ? route->bpp : 10;
		break;
	case Q100_SENINF_TARGET_CAMSV_PDAF:
		seninf->route_pdaf = route->enable;
		seninf->pdaf_w = route->width;
		seninf->pdaf_h = route->height;
		break;
	case Q100_SENINF_TARGET_CAMA_RAW:
		seninf->route_cama = route->enable;
		seninf->cama_w = route->width;
		seninf->cama_h = route->height;
		break;
	default:
		mutex_unlock(&seninf->lock);
		return -EINVAL;
	}
	if (seninf->stream_count > 0)
		seninf_apply_routes_locked(seninf);
	mutex_unlock(&seninf->lock);
	return 0;
}

static int seninf_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct q100_seninf *seninf = to_seninf(sd);
	struct v4l2_subdev *src_sd;
	int ret = 0;

	mutex_lock(&seninf->lock);
	src_sd = seninf_get_active_src_locked(seninf);

	if (enable) {
		if (!src_sd) {
			dev_err(seninf->dev,
				"cannot stream ON: active_cam=%u has no bound sensor\n",
				seninf->active_cam);
			ret = -ENODEV;
			goto out_unlock;
		}
		if (seninf->stream_count > 0) {
			seninf_apply_routes_locked(seninf);
			seninf->stream_count++;
			goto out_unlock;
		}
		ret = pm_runtime_resume_and_get(seninf->dev);
		if (ret < 0)
			goto out_unlock;
		ret = clk_bulk_prepare_enable(seninf->num_clks, seninf->clks);
		if (ret) {
			pm_runtime_put(seninf->dev);
			goto out_unlock;
		}
		if (!seninf->route_raw && !seninf->route_pdaf && !seninf->route_cama)
			seninf->route_raw = true;

		dev_info(seninf->dev,
			 "stream ON: cam=%u csi_port=%u src_port=%u lanes=%u src=%s\n",
			 seninf->active_cam, seninf->csi_port, seninf->src_port,
			 seninf->num_lanes, src_sd->name);

		seninf_apply_routes_locked(seninf);
		ret = v4l2_subdev_call(src_sd, video, s_stream, 1);
		if (ret) {
			dev_err(seninf->dev, "sensor %s stream ON failed: %d\n",
				src_sd->name, ret);
			seninf_disable_hw_locked(seninf);
			clk_bulk_disable_unprepare(seninf->num_clks, seninf->clks);
			pm_runtime_put(seninf->dev);
			goto out_unlock;
		}
		seninf->stream_count = 1;
	} else {
		if (seninf->stream_count == 0)
			goto out_unlock;
		seninf->stream_count--;
		if (seninf->stream_count > 0) {
			seninf_apply_routes_locked(seninf);
			goto out_unlock;
		}
		{
			void __iomem *pbase = seninf_port_base(seninf);
			u32 pkt = readl(pbase + SENINF_CSI2_PACKET_CNT);
			u32 err = readl(pbase + SENINF_CRC_ECC_ERR);
			u32 msz = readl(seninf->base + SENINF_REG_MUX_SIZE);
			u32 chk = readl(seninf->base + SENINF_CAM_MUX0_CHK_RES +
					seninf->raw_mux_id * 0x10U);
			dev_info(seninf->dev,
				 "stream OFF: csi=%u src=%u pkt=0x%08x crc_ecc=0x%08x mux_sz=0x%08x chk_raw=0x%08x\n",
				 seninf->csi_port, seninf->src_port, pkt, err, msz, chk);
		}
		if (src_sd)
			v4l2_subdev_call(src_sd, video, s_stream, 0);
		seninf_disable_hw_locked(seninf);
		clk_bulk_disable_unprepare(seninf->num_clks, seninf->clks);
		pm_runtime_put(seninf->dev);
	}

out_unlock:
	mutex_unlock(&seninf->lock);
	return ret;
}

static int seninf_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt;
	unsigned int i;

	for (i = 0; i < SENINF_PAD_MAX; i++) {
		fmt = v4l2_subdev_state_get_format(sd_state, i);
		fmt->width = 2104;
		fmt->height = 1560;
		fmt->code = (i == SENINF_PAD_SRC_PDAF) ? MEDIA_BUS_FMT_FIXED
						       : MEDIA_BUS_FMT_SRGGB10_1X10;
		fmt->field = V4L2_FIELD_NONE;
		fmt->colorspace = V4L2_COLORSPACE_RAW;
	}
	return 0;
}

static int seninf_set_fmt(struct v4l2_subdev *sd, struct v4l2_subdev_state *sd_state,
			  struct v4l2_subdev_format *fmt)
{
	struct v4l2_mbus_framefmt *dst;

	if (fmt->pad >= SENINF_PAD_MAX)
		return -EINVAL;
	dst = v4l2_subdev_state_get_format(sd_state, fmt->pad);
	*dst = fmt->format;
	if (fmt->pad < SENINF_NUM_SINKS) {
		*v4l2_subdev_state_get_format(sd_state, SENINF_PAD_SRC_RAW) = fmt->format;
		*v4l2_subdev_state_get_format(sd_state, SENINF_PAD_SRC_CAM_A) = fmt->format;
	}
	return 0;
}

static int seninf_async_bound(struct v4l2_async_notifier *notifier,
			      struct v4l2_subdev *sd, struct v4l2_async_connection *asc)
{
	struct q100_seninf *seninf = container_of(notifier, struct q100_seninf, notifier);
	struct seninf_async_conn *sconn = container_of(asc, struct seninf_async_conn, asc);
	u32 sink_pad = sconn->sink_pad;
	int src_pad;

	if (sink_pad >= SENINF_NUM_SINKS)
		return -EINVAL;

	src_pad = media_entity_get_fwnode_pad(&sd->entity, sd->fwnode, MEDIA_PAD_FL_SOURCE);
	if (src_pad < 0)
		src_pad = 0;

	mutex_lock(&seninf->lock);
	seninf->slots[sink_pad].sd = sd;
	mutex_unlock(&seninf->lock);

	dev_info(seninf->dev, "bound sensor '%s' to sink pad %u\n", sd->name, sink_pad);

	return media_create_pad_link(&sd->entity, src_pad,
				     &seninf->sd.entity, sink_pad,
				     (sink_pad == seninf->active_cam) ? MEDIA_LNK_FL_ENABLED : 0);
}

static void seninf_async_unbind(struct v4l2_async_notifier *notifier,
				struct v4l2_subdev *sd, struct v4l2_async_connection *asc)
{
	struct q100_seninf *seninf = container_of(notifier, struct q100_seninf, notifier);
	int i;

	mutex_lock(&seninf->lock);
	for (i = 0; i < SENINF_NUM_SINKS; i++) {
		if (seninf->slots[i].sd == sd)
			seninf->slots[i].sd = NULL;
	}
	mutex_unlock(&seninf->lock);
}

static const struct v4l2_async_notifier_operations seninf_async_ops = {
	.bound = seninf_async_bound,
	.unbind = seninf_async_unbind,
};

/* Live sysfs controls & diagnostics */
static ssize_t active_cam_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	struct v4l2_subdev *sd;

	mutex_lock(&seninf->lock);
	sd = seninf->slots[seninf->active_cam].sd;
	mutex_unlock(&seninf->lock);
	return sysfs_emit(buf, "%u (%s)\n", seninf->active_cam, sd ? sd->name : "unbound");
}

static ssize_t active_cam_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) || val >= SENINF_NUM_SINKS)
		return -EINVAL;

	mutex_lock(&seninf->lock);
	if (seninf->stream_count > 0) {
		mutex_unlock(&seninf->lock);
		return -EBUSY;
	}
	seninf->active_cam = val;
	seninf->csi_port = seninf->slots[val].csi_port;
	seninf->src_port = seninf->slots[val].src_port;
	seninf->num_lanes = seninf->slots[val].num_lanes;
	mutex_unlock(&seninf->lock);
	return count;
}
static DEVICE_ATTR_RW(active_cam);

static ssize_t csi_port_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%u\n", seninf->csi_port);
}

static ssize_t csi_port_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) || val > SENINF_ANA_MAX_PORT)
		return -EINVAL;
	mutex_lock(&seninf->lock);
	if (seninf->stream_count > 0) {
		mutex_unlock(&seninf->lock);
		return -EBUSY;
	}
	seninf->csi_port = val;
	seninf->slots[seninf->active_cam].csi_port = val;
	mutex_unlock(&seninf->lock);
	return count;
}
static DEVICE_ATTR_RW(csi_port);

static ssize_t src_port_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%u\n", seninf->src_port);
}

static ssize_t src_port_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) || val >= SENINF_MAX_SRC_PORT)
		return -EINVAL;
	mutex_lock(&seninf->lock);
	if (seninf->stream_count > 0) {
		mutex_unlock(&seninf->lock);
		return -EBUSY;
	}
	seninf->src_port = val;
	seninf->slots[seninf->active_cam].src_port = val;
	mutex_unlock(&seninf->lock);
	return count;
}
static DEVICE_ATTR_RW(src_port);

static ssize_t lanes_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%u\n", seninf->num_lanes);
}

static ssize_t lanes_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) || (val != 1 && val != 2 && val != 4))
		return -EINVAL;
	mutex_lock(&seninf->lock);
	if (seninf->stream_count > 0) {
		mutex_unlock(&seninf->lock);
		return -EBUSY;
	}
	seninf->num_lanes = val;
	seninf->slots[seninf->active_cam].num_lanes = val;
	mutex_unlock(&seninf->lock);
	return count;
}
static DEVICE_ATTR_RW(lanes);

static ssize_t pkt_cnt_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 pkt = 0, err = 0;

	mutex_lock(&seninf->lock);
	if (seninf->stream_count > 0 && pm_runtime_get_if_in_use(dev) > 0) {
		pkt = readl(seninf_port_base(seninf) + SENINF_CSI2_PACKET_CNT);
		err = readl(seninf_port_base(seninf) + SENINF_CRC_ECC_ERR);
		pm_runtime_put(dev);
	}
	mutex_unlock(&seninf->lock);
	return sysfs_emit(buf, "pkt=0x%08x crc_ecc=0x%08x\n", pkt, err);
}
static DEVICE_ATTR_RO(pkt_cnt);

static ssize_t mux_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 ctrl0 = 0, chk_raw = 0, mux_sz = 0;

	mutex_lock(&seninf->lock);
	if (seninf->stream_count > 0 && pm_runtime_get_if_in_use(dev) > 0) {
		ctrl0 = readl(seninf->base + SENINF_CAM_MUX_CTRL_0);
		chk_raw = readl(seninf->base + SENINF_CAM_MUX0_CHK_RES +
				seninf->raw_mux_id * 0x10U);
		mux_sz = readl(seninf->base + SENINF_REG_MUX_SIZE);
		pm_runtime_put(dev);
	}
	mutex_unlock(&seninf->lock);
	return sysfs_emit(buf, "ctrl0=0x%08x chk_raw=0x%08x mux_size=0x%08x\n",
			  ctrl0, chk_raw, mux_sz);
}
static DEVICE_ATTR_RO(mux_status);

static ssize_t dphy_settle_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "0x%02x\n", seninf->dphy_settle);
}

static ssize_t dphy_settle_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val) || val > 0xff)
		return -EINVAL;
	seninf->dphy_settle = val;
	return count;
}
static DEVICE_ATTR_RW(dphy_settle);

static ssize_t dphy_lane_sel_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	return sysfs_emit(buf, "0x%08x\n", seninf->dphy_lane_sel);
}

static ssize_t dphy_lane_sel_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct q100_seninf *seninf = dev_get_drvdata(dev);
	u32 val;

	if (kstrtou32(buf, 0, &val))
		return -EINVAL;
	seninf->dphy_lane_sel = val;
	return count;
}
static DEVICE_ATTR_RW(dphy_lane_sel);

static struct attribute *seninf_attrs[] = {
	&dev_attr_active_cam.attr,
	&dev_attr_csi_port.attr,
	&dev_attr_src_port.attr,
	&dev_attr_lanes.attr,
	&dev_attr_dphy_settle.attr,
	&dev_attr_dphy_lane_sel.attr,
	&dev_attr_pkt_cnt.attr,
	&dev_attr_mux_status.attr,
	NULL,
};

static const struct attribute_group seninf_attr_group = {
	.attrs = seninf_attrs,
};

static const struct v4l2_subdev_core_ops seninf_core_ops = {
	.command = seninf_command,
};

static const struct v4l2_subdev_video_ops seninf_video_ops = {
	.s_stream = seninf_s_stream,
};

static const struct v4l2_subdev_pad_ops seninf_pad_ops = {
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = seninf_set_fmt,
};

static const struct v4l2_subdev_ops seninf_subdev_ops = {
	.core = &seninf_core_ops,
	.video = &seninf_video_ops,
	.pad = &seninf_pad_ops,
};

static const struct v4l2_subdev_internal_ops seninf_internal_ops = {
	.init_state = seninf_init_state,
};

static int seninf_register_notifier(struct q100_seninf *seninf)
{
	/* Verified UNIWA Q100 physical CSI wiring: cam0(IMX298)=CSI1/SRC2, cam1(GC08A8)=CSI0/SRC0, cam2(OV02A10)=CSI2/SRC4 */
	static const u32 default_csi[SENINF_NUM_SINKS] = { 1, 0, 2 };
	static const u32 default_src[SENINF_NUM_SINKS] = { 2, 0, 4 };
	static const u32 default_lanes[SENINF_NUM_SINKS] = { 4, 4, 1 };
	struct v4l2_fwnode_endpoint vep;
	struct fwnode_handle *ep, *remote;
	struct seninf_async_conn *sconn;
	int i, ret;

	v4l2_async_subdev_nf_init(&seninf->notifier, &seninf->sd);

	for (i = 0; i < SENINF_NUM_SINKS; i++) {
		seninf->slots[i].csi_port = default_csi[i];
		seninf->slots[i].src_port = default_src[i];
		seninf->slots[i].num_lanes = default_lanes[i];

		ep = fwnode_graph_get_endpoint_by_id(dev_fwnode(seninf->dev), i, 0, 0);
		if (!ep)
			continue;

		memset(&vep, 0, sizeof(vep));
		vep.bus_type = V4L2_MBUS_CSI2_DPHY;
		if (v4l2_fwnode_endpoint_parse(ep, &vep) == 0 &&
		    vep.bus.mipi_csi2.num_data_lanes > 0)
			seninf->slots[i].num_lanes = vep.bus.mipi_csi2.num_data_lanes;

		remote = fwnode_graph_get_remote_port_parent(ep);
		if (remote && fwnode_device_is_available(remote)) {
			sconn = v4l2_async_nf_add_fwnode_remote(&seninf->notifier, ep,
								struct seninf_async_conn);
			fwnode_handle_put(remote);
			if (IS_ERR(sconn)) {
				fwnode_handle_put(ep);
				ret = PTR_ERR(sconn);
				goto err_cleanup;
			}
			sconn->sink_pad = i;
		} else if (remote) {
			fwnode_handle_put(remote);
		}
		fwnode_handle_put(ep);
	}

	seninf->notifier.ops = &seninf_async_ops;
	ret = v4l2_async_nf_register(&seninf->notifier);
	if (ret)
		goto err_cleanup;
	return 0;

err_cleanup:
	v4l2_async_nf_cleanup(&seninf->notifier);
	return ret;
}

static int q100_seninf_probe(struct platform_device *pdev)
{
	struct q100_seninf *seninf;
	int i, ret;

	seninf = devm_kzalloc(&pdev->dev, sizeof(*seninf), GFP_KERNEL);
	if (!seninf)
		return -ENOMEM;

	seninf->dev = &pdev->dev;
	seninf->active_cam = 0;
	seninf->csi_port = 1;
	seninf->src_port = 2;
	seninf->num_lanes = 4;
	seninf->dphy_settle = SENINF_DPHY_SETTLE_DEF;
	seninf->dphy_lane_sel = 0;
	seninf->raw_bpp = 10;
	seninf->cama_mux_id = SENINF_MUX_CAMA_DEFAULT;
	seninf->raw_mux_id = SENINF_MUX_CAMSV2_DEFAULT;
	seninf->pdaf_mux_id = SENINF_MUX_CAMSV3_DEFAULT;

	of_property_read_u32(pdev->dev.of_node, "mediatek,cama-mux-id", &seninf->cama_mux_id);
	of_property_read_u32(pdev->dev.of_node, "mediatek,raw-mux-id", &seninf->raw_mux_id);
	of_property_read_u32(pdev->dev.of_node, "mediatek,pdaf-mux-id", &seninf->pdaf_mux_id);

	mutex_init(&seninf->lock);
	platform_set_drvdata(pdev, seninf);

	{
		struct resource *res;
		resource_size_t map_sz;

		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		if (!res)
			return -EINVAL;
		/* Clamp to 0x8000 (0x1a004000..0x1a00bfff) to avoid SMI sub-comm at 0x1a00c000 */
		map_sz = min_t(resource_size_t, resource_size(res), 0x8000);
		seninf->base = devm_ioremap(&pdev->dev, res->start, map_sz);
		if (!seninf->base)
			return -ENOMEM;
	}

	if (platform_get_resource(pdev, IORESOURCE_MEM, 1)) {
		seninf->ana_base = devm_platform_ioremap_resource(pdev, 1);
		if (IS_ERR(seninf->ana_base))
			return PTR_ERR(seninf->ana_base);
	}

	seninf->num_clks = devm_clk_bulk_get_all(&pdev->dev, &seninf->clks);
	if (seninf->num_clks < 0)
		return seninf->num_clks;

	v4l2_subdev_init(&seninf->sd, &seninf_subdev_ops);
	seninf->sd.dev = &pdev->dev;
	seninf->sd.internal_ops = &seninf_internal_ops;
	seninf->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	seninf->sd.entity.function = MEDIA_ENT_F_VID_IF_BRIDGE;
	strscpy(seninf->sd.name, "q100-seninf-isp6s", sizeof(seninf->sd.name));

	for (i = 0; i < SENINF_NUM_SINKS; i++)
		seninf->pads[i].flags = MEDIA_PAD_FL_SINK;
	seninf->pads[SENINF_PAD_SRC_RAW].flags = MEDIA_PAD_FL_SOURCE;
	seninf->pads[SENINF_PAD_SRC_PDAF].flags = MEDIA_PAD_FL_SOURCE;
	seninf->pads[SENINF_PAD_SRC_CAM_A].flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&seninf->sd.entity, SENINF_PAD_MAX, seninf->pads);
	if (ret)
		return ret;

	ret = v4l2_subdev_init_finalize(&seninf->sd);
	if (ret)
		goto err_entity;

	ret = seninf_register_notifier(seninf);
	if (ret)
		goto err_subdev;

	seninf->slots[0].csi_port = seninf->csi_port;
	seninf->slots[0].src_port = seninf->src_port;

	pm_runtime_enable(&pdev->dev);

	ret = sysfs_create_group(&pdev->dev.kobj, &seninf_attr_group);
	if (ret)
		goto err_pm;

	ret = v4l2_async_register_subdev(&seninf->sd);
	if (ret)
		goto err_sysfs;

	dev_info(&pdev->dev, "MT6789 ISP6s SENINF ready (clks=%d, default csi=%u src=%u)\n",
		 seninf->num_clks, seninf->csi_port, seninf->src_port);
	return 0;

err_sysfs:
	sysfs_remove_group(&pdev->dev.kobj, &seninf_attr_group);
err_pm:
	pm_runtime_disable(&pdev->dev);
	v4l2_async_nf_unregister(&seninf->notifier);
	v4l2_async_nf_cleanup(&seninf->notifier);
err_subdev:
	v4l2_subdev_cleanup(&seninf->sd);
err_entity:
	media_entity_cleanup(&seninf->sd.entity);
	return ret;
}

static void q100_seninf_remove(struct platform_device *pdev)
{
	struct q100_seninf *seninf = platform_get_drvdata(pdev);

	v4l2_async_unregister_subdev(&seninf->sd);
	sysfs_remove_group(&pdev->dev.kobj, &seninf_attr_group);
	pm_runtime_disable(&pdev->dev);
	v4l2_async_nf_unregister(&seninf->notifier);
	v4l2_async_nf_cleanup(&seninf->notifier);
	v4l2_subdev_cleanup(&seninf->sd);
	media_entity_cleanup(&seninf->sd.entity);
}

static const struct of_device_id q100_seninf_of_match[] = {
	{ .compatible = "mediatek,mt6789-seninf-isp6s-v4l2" },
	{ }
};
MODULE_DEVICE_TABLE(of, q100_seninf_of_match);

static struct platform_driver q100_seninf_driver = {
	.driver = {
		.name = "q100-seninf-isp6s",
		.of_match_table = q100_seninf_of_match,
	},
	.probe = q100_seninf_probe,
	.remove = q100_seninf_remove,
};
module_platform_driver(q100_seninf_driver);

MODULE_DESCRIPTION("MediaTek MT6789 ISP6s SENINF V4L2 CSI-2 Receiver (UNIWA Q100)");
MODULE_LICENSE("GPL");
