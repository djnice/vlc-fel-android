// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 djnice <djnice@freemail.hu>
/*
 * dvfel_dtm.c - dynamic HDR10 -> SDR tone mapping (included by dvfel.c, Android 5.4 kernels only)
 *
 * When the display path converts HDR10 to SDR, Amlogic's amvecm asks a tone mapping algorithm for 149 OOTF
 * gains for every frame shown (tmo_fw_param_get()->pre_hdr10_tmo_alg; on the Dune firmwares the stock
 * hdr10_tmo_alg.ko). On the S5 that algorithm gets an empty histogram (the S5 HDR2 histogram block does not
 * count there), so its curve never changes: everything above ~530 nits is clipped.
 *
 * While a player asks for it (write "dtm 1 <target nits>" to /dev/dvfel; closing the file or "dtm 0" ends it):
 *   measure: kprobe on vdec_vframe_ready(vdec, vf); a worker reads the decoder's uncompressed double-write
 *     copy of the frame (8-bit NV21, linear, e.g. 960x518 beside a compressed 4K frame), builds a 128-bin
 *     max(R',G',B') histogram (PQ-uniform, limited-range BT.2020), takes the scene peak at dtm_peak_permille,
 *     smooths it (scene cuts jump to it, it rises fast and falls slowly) and turns it into gains: ITU-R
 *     BT.2390 EETF from the scene peak to the target (dvfel_dtm_curve.h), tagged with the frame's buffer;
 *   apply: our algorithm replaces the stock one; it gives the gains made for the frame on screen (found by its
 *     buffer through a kprobe on amvecm_matrix_process), else the newest ones; without fresh measurements
 *     (secure frames, no double-write copy) it hands the call to the stock algorithm.
 * Without HDR -> SDR conversion in the display path amvecm never asks, and nothing changes.
 * "dtm 2" only measures (a player's analyzer: dtm_hist, dtm_avg, dtm_peak), without the algorithm.
 */
#include <linux/kprobes.h>
#include <linux/mm.h>
#include <linux/dma-direction.h>
#include <linux/workqueue.h>
#include <linux/amlogic/media/amvecm/hdr10_tmo_alg.h>

#include "dvfel_dtm_pq.h"
#include "dvfel_dtm_curve.h"

#define DTM_HIST	128
#define DTM_TAGS	16
#define DTM_MRING	8
#define DTM_STALE_NS	(500 * NSEC_PER_MSEC)

static uint dtm_peak_permille = 999;	/* scene peak: this share of pixels at or below it */
module_param(dtm_peak_permille, uint, 0644);
static uint dtm_rise = 8;		/* rise per frame, /16 of the difference */
module_param(dtm_rise, uint, 0644);
static uint dtm_fall = 6;		/* fall per frame, /256 of the difference */
module_param(dtm_fall, uint, 0644);
static uint dtm_cut_permille = 600;	/* histogram change (sum |a-b| / 2 / total) that is a scene cut */
module_param(dtm_cut_permille, uint, 0644);
static int dtm_mstep = 2;		/* sample every n-th pixel and row */
module_param(dtm_mstep, int, 0644);
static int dtm_log;			/* frames between dmesg lines, 0 = off */
module_param(dtm_log, int, 0644);

/* status (read-only) */
static int dtm_on;			/* 1 tone mapping, 2 measuring only (a player's analyzer), 0 off */
module_param(dtm_on, int, 0444);
static uint dtm_hist[DTM_HIST];		/* the last frame's max(R',G',B') histogram, 128 PQ-uniform bins */
static int dtm_hist_n = DTM_HIST;
module_param_array(dtm_hist, uint, &dtm_hist_n, 0444);
static uint dtm_avg;			/* nits: the last frame's average max(R,G,B) in linear light */
module_param(dtm_avg, uint, 0444);
static uint dtm_target;			/* nits -> SDR 1.0, from the player */
module_param(dtm_target, uint, 0444);
static ulong dtm_frames, dtm_cuts, dtm_skipped, dtm_dropped, dtm_calls, dtm_matched, dtm_newest, dtm_stock;
module_param(dtm_frames, ulong, 0444);
module_param(dtm_cuts, ulong, 0444);
module_param(dtm_skipped, ulong, 0444);
module_param(dtm_dropped, ulong, 0444);
module_param(dtm_calls, ulong, 0444);
module_param(dtm_matched, ulong, 0444);
module_param(dtm_newest, ulong, 0444);
module_param(dtm_stock, ulong, 0444);
static uint dtm_peak, dtm_smooth;	/* nits: the last frame's scene peak, the smoothed one */
module_param(dtm_peak, uint, 0444);
module_param(dtm_smooth, uint, 0444);

static DEFINE_MUTEX(dtm_lock);		/* owner, start/stop */
static struct file *dtm_owner;
static struct aml_tmo_reg_sw *dtm_reg;
static void (*dtm_stock_alg)(struct aml_tmo_reg_sw *reg, u32 *gain, int *hist);

static u64 dtm_x[DTM_OE_X];
static u32 dtm_pqx[DTM_OE_X];

struct dtm_tag { phys_addr_t key; u64 t; u32 gain[DTM_OE_X]; bool used; };
static struct dtm_tag dtm_tags[DTM_TAGS];
static unsigned int dtm_tag_next;
static int dtm_newest_i = -1;
static DEFINE_SPINLOCK(dtm_tag_lock);
static phys_addr_t dtm_shown;		/* buffer of the frame going up */

struct dtm_desc { phys_addr_t y, uv; u32 w, h, ys, yr, uvs; };
static struct dtm_desc dtm_ring[DTM_MRING];
static unsigned int dtm_head, dtm_tail;
static DEFINE_SPINLOCK(dtm_ring_lock);
static struct workqueue_struct *dtm_wq;
static void dtm_work_fn(struct work_struct *w);
static DECLARE_WORK(dtm_work, dtm_work_fn);

/* worker state */
static u32 dtm_prev[DTM_HIST];
static bool dtm_have_prev;
static u32 dtm_s;			/* smoothed scene peak, PQ Q16 */

static u32 dtm_nits(u32 q)
{
	return (u32)((dtm_lin_from_pq(q) * 10000 + (DTM_LIN_MAX >> 1)) >> 32);
}

static void dtm_measure(const struct dtm_desc *d)
{
	size_t ylen = (size_t)d->ys * d->yr, uvlen = (size_t)d->uvs * (d->yr / 2);
	u32 hist[DTM_HIST] = {0}, x, r, total = 0, step = clamp(READ_ONCE(dtm_mstep), 1, 8);
	u32 pm = clamp(READ_ONCE(dtm_peak_permille), 500u, 1000u), target = READ_ONCE(dtm_target);
	u32 g[DTM_OE_X], pk, pk_q, diff = 0;
	const u8 *y, *uv;
	unsigned long flags;
	u64 acc = 0, lin = 0;
	bool cut;
	int i;

	if ((dtm_on == 1 && !target) || !pfn_valid(PHYS_PFN(d->y)) || !pfn_valid(PHYS_PFN(d->y + ylen - 1)) ||
	    !pfn_valid(PHYS_PFN(d->uv)) || !pfn_valid(PHYS_PFN(d->uv + uvlen - 1)) ||
	    codec_mm_video_tvp_enabled()) {
		dtm_skipped++;
		return;
	}
	y = phys_to_virt(d->y);
	uv = phys_to_virt(d->uv);
	codec_mm_dma_flush((void *)y, ylen, DMA_FROM_DEVICE);
	codec_mm_dma_flush((void *)uv, uvlen, DMA_FROM_DEVICE);
	for (r = 0; r < d->h; r += step) {
		const u8 *yl = y + (size_t)r * d->ys, *cl = uv + (size_t)(r / 2) * d->uvs;

		for (x = 0; x < d->w; x += step) {
			const u8 *c = cl + (x & ~1u);
			/* NV21: Cr first; 2^20 scale: y = (Y-16)/219, c = (C-128)/224; BT.2020 NCL */
			int yy = (yl[x] - 16) * 4788, v = (c[0] - 128) * 4681, u = (c[1] - 128) * 4681;
			int R = yy + ((v * 1510) >> 10), B = yy + ((u * 1927) >> 10);
			int G = yy - ((u * 168) >> 10) - ((v * 585) >> 10);

			hist[clamp(max3(R, G, B) >> 13, 0, DTM_HIST - 1)]++;
			total++;
		}
	}
	if (!total)
		return;
	/* the analyzer's figures: the histogram and the average (bin centres in linear light) */
	for (i = 0; i < DTM_HIST; i++)
		lin += (u64)hist[i] * (dtm_lin_from_pq(i * 512 + 256) >> 8);
	memcpy(dtm_hist, hist, sizeof(dtm_hist));
	dtm_avg = (u32)((div_u64(lin, total) * 10000) >> 24);
	/* the scene peak: the upper edge of the bin holding the peak_permille pixel */
	for (pk = 0; pk < DTM_HIST - 1; pk++) {
		acc += hist[pk];
		if (acc * 1000 >= (u64)total * pm)
			break;
	}
	pk_q = (pk + 1) * 512;
	if (dtm_have_prev) {
		for (i = 0; i < DTM_HIST; i++)
			diff += hist[i] > dtm_prev[i] ? hist[i] - dtm_prev[i] : dtm_prev[i] - hist[i];
		cut = (u64)diff * 1000 / 2 >= (u64)total * READ_ONCE(dtm_cut_permille);
	} else {
		cut = true;
	}
	memcpy(dtm_prev, hist, sizeof(dtm_prev));
	dtm_have_prev = true;
	if (cut) {
		dtm_s = pk_q;
		dtm_cuts++;
	} else if (pk_q > dtm_s) {
		dtm_s += ((pk_q - dtm_s) * min(READ_ONCE(dtm_rise), 16u) + 15) / 16;
	} else {
		dtm_s -= ((dtm_s - pk_q) * min(READ_ONCE(dtm_fall), 256u)) / 256;
	}
	dtm_frames++;
	dtm_peak = dtm_nits(pk_q);
	dtm_smooth = dtm_nits(dtm_s);
	if (dtm_on != 1)
		return;	/* measuring only */
	dtm_gains(g, dtm_x, dtm_pqx, dtm_s, clamp(target, 100u, 10000u));

	spin_lock_irqsave(&dtm_tag_lock, flags);
	i = dtm_tag_next++ % DTM_TAGS;
	dtm_tags[i].key = d->y;
	dtm_tags[i].t = ktime_get_ns();
	memcpy(dtm_tags[i].gain, g, sizeof(g));
	dtm_tags[i].used = true;
	dtm_newest_i = i;
	spin_unlock_irqrestore(&dtm_tag_lock, flags);

	if (dtm_log > 0 && (dtm_frames % dtm_log == 1 || cut))
		pr_info(DRV_NAME ": dtm #%lu%s peak %u nits, smoothed %u, target %u; shown %lu (matched %lu, newest %lu, stock %lu)\n",
			dtm_frames, cut ? " cut" : "", dtm_peak, dtm_smooth, target,
			dtm_calls, dtm_matched, dtm_newest, dtm_stock);
}

static void dtm_work_fn(struct work_struct *w)
{
	struct dtm_desc d;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&dtm_ring_lock, flags);
		if (dtm_tail == dtm_head) {
			spin_unlock_irqrestore(&dtm_ring_lock, flags);
			return;
		}
		d = dtm_ring[dtm_tail++ % DTM_MRING];
		spin_unlock_irqrestore(&dtm_ring_lock, flags);
		dtm_measure(&d);
	}
}

/* decoder thread: a frame is ready (display order); only its description is taken here */
static int dtm_ready_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct vframe_s *vf = (const struct vframe_s *)regs->regs[1];
	const struct canvas_config_s *c0, *c1;
	struct dtm_desc *d;
	unsigned long flags;

	if (!vf)
		return 0;
	c0 = &vf->canvas0_config[0];
	c1 = &vf->canvas0_config[1];
	if ((vf->flag & VFRAME_FLAG_VIDEO_SECURE) || vf->mem_sec || (vf->type & VIDTYPE_NO_DW) ||
	    vf->plane_num != 2 || c0->block_mode || !c0->phy_addr || !c1->phy_addr ||
	    !vf->width || !vf->height || vf->width > c0->width || vf->height > c0->height)
		return 0;
	spin_lock_irqsave(&dtm_ring_lock, flags);
	if (dtm_head - dtm_tail >= DTM_MRING) {
		dtm_tail++;
		dtm_dropped++;
	}
	d = &dtm_ring[dtm_head++ % DTM_MRING];
	d->y = c0->phy_addr;
	d->uv = c1->phy_addr;
	d->w = vf->width;
	d->h = vf->height;
	d->ys = c0->width;
	d->yr = c0->height;
	d->uvs = c1->width;
	spin_unlock_irqrestore(&dtm_ring_lock, flags);
	queue_work(dtm_wq, &dtm_work);
	return 0;
}
static struct kprobe dtm_ready_kp = { .symbol_name = "vdec_vframe_ready", .pre_handler = dtm_ready_pre };

/* vsync: amvecm_matrix_process(vf, vf_rpt, ...) comes before the tone curve step */
static int dtm_shown_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct vframe_s *vf = (const struct vframe_s *)regs->regs[0];

	if (!vf)
		vf = (const struct vframe_s *)regs->regs[1];
	if (vf)
		WRITE_ONCE(dtm_shown, vf->canvas0_config[0].phy_addr);
	return 0;
}
static struct kprobe dtm_shown_kp = { .symbol_name = "amvecm_matrix_process", .pre_handler = dtm_shown_pre };

/* amvecm, vsync: the gains for the frame going up */
static void dtm_alg(struct aml_tmo_reg_sw *reg, u32 *gain, int *hist)
{
	phys_addr_t key = READ_ONCE(dtm_shown);
	unsigned long flags;
	int i, use = -1;
	bool matched = false;

	dtm_calls++;
	spin_lock_irqsave(&dtm_tag_lock, flags);
	for (i = 0; i < DTM_TAGS && key; i++)
		if (dtm_tags[i].used && dtm_tags[i].key == key) {
			use = i;
			matched = true;
			break;
		}
	if (use < 0 && dtm_newest_i >= 0 && ktime_get_ns() - dtm_tags[dtm_newest_i].t < DTM_STALE_NS)
		use = dtm_newest_i;
	if (use >= 0)
		memcpy(gain, dtm_tags[use].gain, sizeof(u32) * DTM_OE_X);
	spin_unlock_irqrestore(&dtm_tag_lock, flags);
	if (use >= 0) {
		if (matched)
			dtm_matched++;
		else
			dtm_newest++;
		return;
	}
	dtm_stock++;
	if (dtm_stock_alg)
		dtm_stock_alg(reg, gain, hist);
}

/* dtm_lock held */
static void dtm_stop(void)
{
	if (!dtm_on)
		return;
	if (dtm_on == 1) {
		if (dtm_reg && READ_ONCE(dtm_reg->pre_hdr10_tmo_alg) == dtm_alg)
			WRITE_ONCE(dtm_reg->pre_hdr10_tmo_alg, dtm_stock_alg);
		msleep(50);	/* a call already running ends within a vsync */
		unregister_kprobe(&dtm_shown_kp);
	}
	unregister_kprobe(&dtm_ready_kp);
	flush_workqueue(dtm_wq);
	dtm_on = 0;
	pr_info(DRV_NAME ": dtm off after %lu frames (shown %lu: matched %lu, newest %lu, stock %lu)\n",
		dtm_frames, dtm_calls, dtm_matched, dtm_newest, dtm_stock);
}

/* dtm_lock held; mode 1 tone mapping, 2 measuring only */
static int dtm_start(int mode)
{
	unsigned long flags;
	int ret;

	if (dtm_on == mode)
		return 0;
	dtm_stop();
	if (!dtm_wq)
		return -ENOMEM;
	dtm_reg = tmo_fw_param_get();
	if (!dtm_reg)
		return -ENODEV;
	spin_lock_irqsave(&dtm_tag_lock, flags);
	memset(dtm_tags, 0, sizeof(dtm_tags));
	dtm_newest_i = -1;
	spin_unlock_irqrestore(&dtm_tag_lock, flags);
	dtm_have_prev = false;
	dtm_frames = dtm_cuts = dtm_skipped = dtm_dropped = 0;
	dtm_calls = dtm_matched = dtm_newest = dtm_stock = 0;
	dtm_shown = 0;
	/* both kprobes can be registered again after an unregister */
	dtm_ready_kp.addr = NULL;
	dtm_ready_kp.flags = 0;
	dtm_shown_kp.addr = NULL;
	dtm_shown_kp.flags = 0;
	memset(dtm_hist, 0, sizeof(dtm_hist));
	dtm_peak = dtm_smooth = dtm_avg = 0;
	if (mode == 1) {
		ret = register_kprobe(&dtm_shown_kp);
		if (ret) {
			pr_warn(DRV_NAME ": dtm: no kprobe on amvecm_matrix_process (%d)\n", ret);
			return ret;
		}
	}
	/* (dtm_on before the probe: the first frame's worker reads it) */
	dtm_on = mode;
	ret = register_kprobe(&dtm_ready_kp);
	if (ret) {
		dtm_on = 0;
		if (mode == 1)
			unregister_kprobe(&dtm_shown_kp);
		pr_warn(DRV_NAME ": dtm: no kprobe on vdec_vframe_ready (%d)\n", ret);
		return ret;
	}
	if (mode == 2) {
		pr_info(DRV_NAME ": dtm measuring only\n");
		return 0;
	}
	dtm_stock_alg = READ_ONCE(dtm_reg->pre_hdr10_tmo_alg);
	if (dtm_stock_alg == dtm_alg)
		dtm_stock_alg = NULL;
	WRITE_ONCE(dtm_reg->pre_hdr10_tmo_alg, dtm_alg);
	pr_info(DRV_NAME ": dtm on, target %u nits (stock algorithm %ps)\n", dtm_target, dtm_stock_alg);
	return 0;
}

/* /dev/dvfel write: "dtm 1 <target nits>", "dtm 2" (measuring only) or "dtm 0" */
static ssize_t dvfel_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	char buf[32];
	int on = 0, n, ret = 0;
	uint nits = 0;

	if (!len || len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	n = sscanf(buf, "dtm %d %u", &on, &nits);
	if (n < 1 || on < 0 || on > 2 || (on == 1 && (n < 2 || nits < 100 || nits > 10000)))
		return -EINVAL;
	mutex_lock(&dtm_lock);
	if (on) {
		if (on == 1)
			WRITE_ONCE(dtm_target, nits);
		dtm_owner = f;
		ret = dtm_start(on);
		if (ret)
			dtm_owner = NULL;
	} else if (dtm_owner == f) {
		dtm_stop();
		dtm_owner = NULL;
	}
	mutex_unlock(&dtm_lock);
	return ret ? ret : len;
}

static void dtm_release(struct file *f)
{
	mutex_lock(&dtm_lock);
	if (dtm_owner == f) {
		dtm_stop();
		dtm_owner = NULL;
	}
	mutex_unlock(&dtm_lock);
}

static void dtm_init(void)
{
	int i;

	dtm_gen_oe_x(dtm_x);
	for (i = 0; i < DTM_OE_X; i++)
		dtm_pqx[i] = dtm_pq_from_lin(dtm_x[i]);
	dtm_wq = alloc_ordered_workqueue(DRV_NAME "_dtm", WQ_HIGHPRI);
}

static void dtm_exit(void)
{
	mutex_lock(&dtm_lock);
	dtm_stop();
	dtm_owner = NULL;
	mutex_unlock(&dtm_lock);
	if (dtm_wq)
		destroy_workqueue(dtm_wq);
}
