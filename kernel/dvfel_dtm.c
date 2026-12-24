// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 djnice <djnice@freemail.hu>
/*
 * dvfel_dtm.c - dynamic HDR10 -> SDR tone mapping: the video processor module dvfel_vp (vp/dvfel_vp.c includes it;
 * dvfel.c did up to 2026.12.18.x), Android 5.4 kernels only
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
 * "dtm 2" only measures (a player's analyzer: dtm_hist, dtm_avg, dtm_peak; its subtitles' colour: dtm_rgb, dtm_cuts),
 * without the algorithm.
 * "dtm 3 <nits>": HDR10 output; "dtm 5 <nits>": Dolby Vision through the box's Dolby core (HDR10 output), then our
 * curve (see the mode 5 section below).
 */
#include <linux/kprobes.h>
#include <linux/mm.h>
#include <linux/dma-direction.h>
#include <linux/workqueue.h>
#include <linux/kallsyms.h>
#include <linux/amlogic/media/amvecm/hdr10_tmo_alg.h>
#include <linux/amlogic/media/amvecm/hdr2_ext.h>
#include <linux/amlogic/media/amvecm/amvecm.h>
#include <linux/amlogic/media/registers/register_map.h>
#include <linux/amlogic/media/utils/vdec_reg.h>
#include <linux/amlogic/media/vout/vinfo.h>
#include <linux/amlogic/media/vout/vout_notify.h>

/* tone mapping modes: 1 SDR output, 3 HDR10 output, 5 after the Dolby core's HDR10 output (2: measuring only) */
#define DTM_MAPS(m)	((m) == 1 || (m) == 3 || (m) == 5)
struct matrix_s;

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
static int dtm_mstep = 2;		/* sample every n-th pixel and row; 0: about 960 a row (a 4K copy's every pixel: ~3x the time) */
module_param(dtm_mstep, int, 0644);
/*
 * small highlights: this share (%) of the way from the dtm_peak_permille point to the 99.99 % point is added to the
 * scene peak, so a few bright pixels (a lamp, a specular) are not clipped flat. 0: the per mille point alone
 */
static uint dtm_hl = 25;
module_param(dtm_hl, uint, 0644);
/* left out of the measurement: 1 the black bars (letterbox, pillarbox), 2 burned-in subtitles at the bottom; 3 both */
static uint dtm_skip = 3;
module_param(dtm_skip, uint, 0644);
/*
 * status: the last frame's measured area - rows top, bottom (end), columns left, right (end) of the double-write copy,
 * its width and height, and which bars could be told (bit 0 top, 1 bottom, 2 left, 3 right: not one darker than
 * DTM_BAR_MAX deep - a dark scene); subtitle samples left out, time (us)
 */
static uint dtm_area[7];
static int dtm_area_n = 7;
module_param_array(dtm_area, uint, &dtm_area_n, 0444);
static uint dtm_sub_px, dtm_meas_us, dtm_hi;
module_param(dtm_hi, uint, 0444);
module_param(dtm_sub_px, uint, 0444);
module_param(dtm_meas_us, uint, 0444);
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
/*
 * the last frame's average colour: R', G', B' (the stream's own transfer - PQ, HLG or SDR gamma - 0..1023), for a
 * player's subtitles in the scene's colour (djnice/cinefuze#24); with dtm_cuts a player changes them at a cut
 */
static uint dtm_rgb[3];
/*
 * the last frame's dominant tone: its colourful samples (chroma above ~6 %, not near black) sorted into 8 hue sectors
 * of the Cb / Cr plane; of the strongest three neighbouring sectors the mean Cb, Cr (x1024 of the full chroma scale:
 * -512..512) and their share of the picture (per mille) - the scene's tint. The plain average greys it out (a film's
 * average is a warm grey nearly always), so does all of the colourful samples' mean (a green and magenta scene's
 * chroma cancels). A player's subtitles take it (djnice/cinefuze#24, madVR's DSO idea).
 */
static int dtm_tone[3];
static int dtm_tone_n = 3;
module_param_array(dtm_tone, int, &dtm_tone_n, 0444);

/* a chroma's hue sector, 0..7 counterclockwise from +Cb (45 degrees each) */
static int dtm_hue_sector(int u, int v)
{
	int au = abs(u), av = abs(v);

	if (u > 0 && v >= 0)
		return av > au ? 1 : 0;
	if (u <= 0 && v > 0)
		return av > au ? 2 : 3;
	if (u < 0 && v <= 0)
		return av > au ? 5 : 4;
	return av > au ? 6 : 7;
}
static int dtm_rgb_n = 3;
module_param_array(dtm_rgb, uint, &dtm_rgb_n, 0444);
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

/*
 * a decoded picture's double-write copy: w x h of it (a 4K picture's is a quarter of it, 960 wide, on the S928X), fw
 * the decoded picture's own width (the base layer / enhancement layer choice: the EL's copy is wider than the BL's)
 */
struct dtm_desc { phys_addr_t y, uv; u32 w, h, ys, yr, uvs, fw; bool bt709; };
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
static u32 dtm_maxw;			/* the widest frame measured (an enhancement layer's are skipped) */
static uint dtm_dv_src = 1000;		/* nits: the Dolby core's HDR10 target (the scene peak's ceiling in mode 5) */
module_param(dtm_dv_src, uint, 0644);

/*
 * Picture controls ("dtmp <name> <value>" on /dev/dvfel, live; a player's sliders): knee and shadow shape the curve
 * (dvfel_dtm_curve.h), speed scales the peak's rise and fall (25..400 %); target (nits) and peak (dtm_peak_permille)
 * as before. A change makes the curve again from the last smoothed peak at once (dtm_regain).
 */
static int dtm_knee, dtm_shadow;
static uint dtm_speed = 100;
module_param(dtm_knee, int, 0644);
module_param(dtm_shadow, int, 0644);
module_param(dtm_speed, uint, 0644);
static atomic_t dtm_par_gen = ATOMIC_INIT(0);
/*
 * "1:1 wherever it can be": the knee start no lower than the scene's dtm_auto_knee per mille pixel (smoothed, dtm_kf),
 * so a scene's bulk stays 1:1 and only its top is compressed (0: the plain BT.2390 knee). white (0..100): highlights
 * whitened towards the top through the chroma gain stage - towards grey, so always inside the gamut, hue kept.
 */
static uint dtm_auto_knee = 980;
module_param(dtm_auto_knee, uint, 0644);
static int dtm_white;
module_param(dtm_white, int, 0644);
static u32 dtm_kf;			/* smoothed knee floor, PQ Q16 */

/*
 * Auto black floor (Tesseract VP's idea): a film mastered with its black raised (a grey veil over every dark scene)
 * is brought down gently - learned over the title, never shot by shot, so a foggy or a night scene stays as graded.
 * Every frame's darkest 0.5 % (its max(R',G',B'), PQ in 1/512 steps up to 0.125; bars and burned-in subtitles left
 * out) goes into a histogram of the title's frames; once 240 frames with dark parts were seen, the floor is its 10 %
 * point (inserted black frames, a black logo: under it), capped at PQ 0.12 and eased in; dtm_floor % of it taken off
 * by the curve (dtm_gains), with HDR10 / HDR10+ (modes 1 and 3: the Dolby core maps a Dolby Vision film's black).
 */
#define DTM_FL_BINS	64
#define DTM_FL_MAX	7864	/* PQ 0.12 */
static uint dtm_floor = 70;
module_param(dtm_floor, uint, 0644);
static uint dtm_floor_mn;		/* status: the title's floor now, milli-nits */
module_param(dtm_floor_mn, uint, 0444);
static u32 dtm_fh[DTM_FL_BINS], dtm_fh_n, dtm_fl_q;
static u64 dtm_fl_acc;			/* dtm_fl_q << 8, eased */

/*
 * Mode 5 with the Dolby core's SDR output (dtm5_sdr): the curve to the target as SDR white (as mode 1), on a full
 * scale of at least DTM5_SDR_N nits - the stage's gains reach 4095 / 64 only - and the PQ table brings that full scale's
 * target to the Dolby core's own SDR target (its white: core 3 makes SDR of 0..that), dtm5_scale
 */
#define DTM5_SDR_N	160
static int dtm5_sdr;

static u32 dtm_norm(u32 target)
{
	return (dtm_on == 5 && READ_ONCE(dtm5_sdr)) ? max(target, (u32)DTM5_SDR_N) : target;
}

static void dtm_curve(u32 *g, u32 lw_q, u32 target)
{
	target = clamp(target, 100u, 10000u);
	dtm_gains_n(g, dtm_x, dtm_pqx, lw_q, target, dtm_norm(target), READ_ONCE(dtm_knee), READ_ONCE(dtm_shadow),
		    READ_ONCE(dtm_auto_knee) ? READ_ONCE(dtm_kf) : 0,
		    (dtm_on == 1 || dtm_on == 3) ? READ_ONCE(dtm_fl_q) : 0, READ_ONCE(dtm_floor));
}

static u32 dtm_nits(u32 q)
{
	return (u32)((dtm_lin_from_pq(q) * 10000 + (DTM_LIN_MAX >> 1)) >> 32);
}

/* black: an 8-bit luma below this (PQ ~0.07, a quarter nit; SDR near black) */
#define DTM_BLACK	32
/* a bar is at most this share (%) of the picture on a side - more is a dark scene, not a bar */
#define DTM_BAR_MAX	30

/* a row (every 4th sample) at least 85 % black: a bar's, burned-in subtitles in it too */
static bool dtm_row_dark(const u8 *l, u32 x0, u32 x1)
{
	u32 x, n = 0, dk = 0;

	for (x = x0; x < x1; x += 4, n++)
		dk += l[x] < DTM_BLACK;
	return n && dk * 100 >= n * 85;
}

static bool dtm_col_dark(const u8 *y, u32 ys, u32 x, u32 r0, u32 r1)
{
	u32 r, n = 0, dk = 0;

	for (r = r0; r < r1; r += 4, n++)
		dk += y[(size_t)r * ys + x] < DTM_BLACK;
	return n && dk * 100 >= n * 85;
}

/*
 * The picture inside its black bars: a[0..1] rows top / bottom (end), a[2..3] columns left / right (end) of the
 * double-write copy. A side darker than DTM_BAR_MAX deep is a dark scene's, not a bar: none there.
 */
static void dtm_find_bars(const u8 *y, const struct dtm_desc *d, u32 *a)
{
	u32 w = d->w, h = d->h, r, x;

	for (r = 0; r < h * DTM_BAR_MAX / 100 && dtm_row_dark(y + (size_t)r * d->ys, 0, w); r += 2)
		;
	a[6] = 0;
	a[0] = r < h * DTM_BAR_MAX / 100 ? (a[6] |= 1, r) : 0;
	for (r = h; r > h - h * DTM_BAR_MAX / 100 && dtm_row_dark(y + (size_t)(r - 1) * d->ys, 0, w); r -= 2)
		;
	a[1] = r > h - h * DTM_BAR_MAX / 100 ? (a[6] |= 2, r) : h;
	for (x = 0; x < w * DTM_BAR_MAX / 100 && dtm_col_dark(y, d->ys, x, a[0], a[1]); x += 2)
		;
	a[2] = x < w * DTM_BAR_MAX / 100 ? (a[6] |= 4, x) : 0;
	for (x = w; x > w - w * DTM_BAR_MAX / 100 && dtm_col_dark(y, d->ys, x - 1, a[0], a[1]); x -= 2)
		;
	a[3] = x > w - w * DTM_BAR_MAX / 100 ? (a[6] |= 8, x) : w;
}

/* flank: within this many samples of a subtitle's stroke, on both sides, the picture is dark (its outline, the scene) */
static uint dtm_sub_flank = 10;
module_param(dtm_sub_flank, uint, 0644);
/* a subtitle's stroke is at least this bright (8-bit luma: PQ ~0.46, ~60 nits; SDR a light grey) */
static uint dtm_sub_min = 117;
module_param(dtm_sub_min, uint, 0644);

/*
 * A burned-in subtitle's sample (the subtitle zone only): white or yellow, bright, and a thin stroke - dark within
 * dtm_sub_flank on both sides, across or up and down (its outline or the scene behind). A lamp or a sunlit patch is
 * wider than that and stays in.
 */
static bool dtm_sub_stroke(const u8 *y, const struct dtm_desc *d, const u8 *c, u32 x, u32 r, const u32 *a)
{
	const u8 *yl = y + (size_t)r * d->ys;
	int v = yl[x], lim = v / 2, k, fl = clamp(READ_ONCE(dtm_sub_flank), 1u, 12u);
	bool lo = false, hi = false;

	/* (NV21: Cr, Cb) white: no colour; yellow: red a little, blue well below */
	if (v < (int)READ_ONCE(dtm_sub_min) || c[0] > 128 + 24 || c[0] < 128 - 24 || c[1] > 128 + 16)
		return false;
	for (k = 1; k <= fl; k++) {
		lo |= x >= k && yl[x - k] < lim;
		hi |= x + k < d->w && yl[x + k] < lim;
	}
	if (lo && hi)
		return true;
	lo = hi = false;
	for (k = 1; k <= fl; k++) {
		lo |= r >= k && yl[(long)x - (long)k * d->ys] < lim;
		hi |= r + k < d->h && yl[(long)x + (long)k * d->ys] < lim;
	}
	return lo && hi;
}

static void dtm_measure(const struct dtm_desc *d)
{
	size_t ylen = (size_t)d->ys * d->yr, uvlen = (size_t)d->uvs * (d->yr / 2);
	int ms = READ_ONCE(dtm_mstep);
	u32 hist[DTM_HIST] = {0}, x, r, total = 0, step = ms > 0 ? min(ms, 8) : max(1u, (d->w + 959) / 960);
	u32 lowh[DTM_FL_BINS] = {0};
	u32 pm = clamp(READ_ONCE(dtm_peak_permille), 500u, 1000u), target = READ_ONCE(dtm_target);
	u32 g[DTM_OE_X], pk, pk_q, kf_q, diff = 0, area[7], sub_r, subs = 0, skip = READ_ONCE(dtm_skip);
	u64 t0 = ktime_get_ns();
	const u8 *y, *uv;
	unsigned long flags;
	u64 acc = 0, lin = 0, sr = 0, sg = 0, sb = 0;
	s64 tu[8] = {0}, tv[8] = {0};
	u32 tn[8] = {0};
	/* YCbCr -> R'G'B' (x1024): BT.2020 NCL, or BT.709 (an SDR stream's: the colour's average only, the peak is HDR's) */
	const int kr = d->bt709 ? 1613 : 1510, kb = d->bt709 ? 1900 : 1927;
	const int kgu = d->bt709 ? 192 : 168, kgv = d->bt709 ? 479 : 585;
	bool cut;
	int i;

	/*
	 * a Dolby Vision enhancement layer's frame (FEL: 1080p beside the 4K base) - by the decoded width: the base layer's
	 * double-write copy is the narrower one (960 beside the EL's 1920: the EL measured as the film, a flat mid grey)
	 */
	if (d->fw * 3 < dtm_maxw * 2) {
		dtm_skipped++;
		return;
	}
	/* (the EL's frame can come first: the base layer's, wider, starts the film again - a cut) */
	if (dtm_maxw && d->fw * 2 > dtm_maxw * 3)
		dtm_have_prev = false;
	dtm_maxw = max(dtm_maxw, d->fw);
	if ((DTM_MAPS(dtm_on) && !target) || !pfn_valid(PHYS_PFN(d->y)) || !pfn_valid(PHYS_PFN(d->y + ylen - 1)) ||
	    !pfn_valid(PHYS_PFN(d->uv)) || !pfn_valid(PHYS_PFN(d->uv + uvlen - 1)) ||
	    codec_mm_video_tvp_enabled()) {
		dtm_skipped++;
		return;
	}
	y = phys_to_virt(d->y);
	uv = phys_to_virt(d->uv);
	codec_mm_dma_flush((void *)y, ylen, DMA_FROM_DEVICE);
	codec_mm_dma_flush((void *)uv, uvlen, DMA_FROM_DEVICE);
	/*
	 * the picture inside its black bars (Tesseract VP's idea: the bars and burned-in subtitles don't count): the bars'
	 * black left out of the average and the percentiles, subtitles in them with it; in the picture's lower quarter the
	 * strokes of burned-in white / yellow subtitles too (a 200-nit line over a 20-nit night scene set its peak)
	 */
	area[0] = 0;
	area[1] = d->h;
	area[2] = 0;
	area[3] = d->w;
	area[4] = d->w;
	area[5] = d->h;
	area[6] = 0;
	if (skip & 1)
		dtm_find_bars(y, d, area);
	sub_r = (skip & 2) ? area[1] - (area[1] - area[0]) / 4 : area[1];
	for (r = area[0]; r < area[1]; r += step) {
		const u8 *yl = y + (size_t)r * d->ys, *cl = uv + (size_t)(r / 2) * d->uvs;

		for (x = area[2]; x < area[3]; x += step) {
			const u8 *c = cl + (x & ~1u);
			int yy, v, u;

			if (r >= sub_r && dtm_sub_stroke(y, d, c, x, r, area)) {
				subs++;
				continue;
			}
			/* NV21: Cr first; 2^20 scale: y = (Y-16)/219, c = (C-128)/224 */
			yy = (yl[x] - 16) * 4788;
			v = (c[0] - 128) * 4681;
			u = (c[1] - 128) * 4681;
			{
			int R = yy + ((v * kr) >> 10), B = yy + ((u * kb) >> 10);
			int G = yy - ((u * kgu) >> 10) - ((v * kgv) >> 10);

			hist[clamp(max3(R, G, B) >> 13, 0, DTM_HIST - 1)]++;
			if (max3(R, G, B) < (DTM_FL_BINS << 11))
				lowh[max(max3(R, G, B), 0) >> 11]++;
			sr += clamp(R, 0, 1 << 20);
			sg += clamp(G, 0, 1 << 20);
			sb += clamp(B, 0, 1 << 20);
			/* (the colourful ones: chroma |u| + |v| above ~6 %, luma above ~6 %) */
			if (yy > 63000 && abs(u) + abs(v) > 63000) {
				int o = dtm_hue_sector(u, v);

				tu[o] += u;
				tv[o] += v;
				tn[o]++;
			}
			total++;
			}
		}
	}
	memcpy(dtm_area, area, sizeof(dtm_area));
	dtm_sub_px = subs;
	dtm_meas_us = (u32)div_u64(ktime_get_ns() - t0, 1000);
	if (!total)
		return;
	/* the analyzer's figures: the histogram and the average (bin centres in linear light) */
	for (i = 0; i < DTM_HIST; i++)
		lin += (u64)hist[i] * (dtm_lin_from_pq(i * 512 + 256) >> 8);
	memcpy(dtm_hist, hist, sizeof(dtm_hist));
	dtm_rgb[0] = (uint)(div_u64(sr, total) >> 10);
	dtm_rgb[1] = (uint)(div_u64(sg, total) >> 10);
	dtm_rgb[2] = (uint)(div_u64(sb, total) >> 10);
	/* the dominant tone: the strongest three neighbouring hue sectors */
	{
		int o, best = 0;
		u32 bn = 0, wn;

		for (o = 0; o < 8; o++) {
			wn = tn[(o + 7) & 7] + tn[o] + tn[(o + 1) & 7];
			if (wn > bn) {
				bn = wn;
				best = o;
			}
		}
		if (bn) {
			s64 wu = tu[(best + 7) & 7] + tu[best] + tu[(best + 1) & 7];
			s64 wv = tv[(best + 7) & 7] + tv[best] + tv[(best + 1) & 7];

			dtm_tone[0] = (int)(div_s64(wu, bn) >> 10);
			dtm_tone[1] = (int)(div_s64(wv, bn) >> 10);
		} else {
			dtm_tone[0] = 0;
			dtm_tone[1] = 0;
		}
		dtm_tone[2] = (int)div_u64((u64)bn * 1000, total);
	}
	dtm_avg =(u32)((div_u64(lin, total) * 10000) >> 24);
	/* the scene peak: the upper edge of the bin holding the peak_permille pixel */
	for (pk = 0; pk < DTM_HIST - 1; pk++) {
		acc += hist[pk];
		if (acc * 1000 >= (u64)total * pm)
			break;
	}
	pk_q = (pk + 1) * 512;
	/* small highlights: part of the way up to the 99.99 % point (dtm_hl) */
	{
		u32 hb = pk, hl = min(READ_ONCE(dtm_hl), 100u);

		while (hb < DTM_HIST - 1 && acc * 10000 < (u64)total * 9999)
			acc += hist[++hb];
		dtm_hi = dtm_nits((hb + 1) * 512);
		if (hl && hb > pk)
			pk_q += (hb - pk) * 512 * hl / 100;
	}
	/* the black floor: this frame's darkest 0.5 % into the title's histogram, the title's floor from it */
	{
		u64 a3 = 0;
		u32 fb, tb;

		for (fb = 0; fb < DTM_FL_BINS; fb++) {
			a3 += lowh[fb];
			if (a3 * 1000 >= (u64)total * 5)
				break;
		}
		if (fb < DTM_FL_BINS) {
			dtm_fh[fb]++;
			dtm_fh_n++;
		}
		if (dtm_fh_n >= 240) {
			for (a3 = 0, tb = 0; tb < DTM_FL_BINS - 1; tb++) {
				a3 += dtm_fh[tb];
				if (a3 * 10 >= dtm_fh_n)
					break;
			}
			/* (the bin's lower edge: the darker side) */
			dtm_fl_acc += div_s64(((s64)min(tb * 128, (u32)DTM_FL_MAX) << 8) - (s64)dtm_fl_acc, 512);
			dtm_fl_q = (u32)(dtm_fl_acc >> 8);
			dtm_floor_mn = (u32)((dtm_lin_from_pq(dtm_fl_q) * 10000000ULL) >> 32);
		}
	}
	/* the knee floor: the bin holding the dtm_auto_knee per mille pixel */
	{
		u32 kb, akp = clamp(READ_ONCE(dtm_auto_knee), 500u, 999u);
		u64 a2 = 0;

		for (kb = 0; kb < DTM_HIST - 1; kb++) {
			a2 += hist[kb];
			if (a2 * 1000 >= (u64)total * akp)
				break;
		}
		kf_q = (kb + 1) * 512;
	}
	if (dtm_have_prev) {
		for (i = 0; i < DTM_HIST; i++)
			diff += hist[i] > dtm_prev[i] ? hist[i] - dtm_prev[i] : dtm_prev[i] - hist[i];
		cut = (u64)diff * 1000 / 2 >= (u64)total * READ_ONCE(dtm_cut_permille);
	} else {
		cut = true;
	}
	memcpy(dtm_prev, hist, sizeof(dtm_prev));
	dtm_have_prev = true;
	/* (as the peak: a cut jumps, else it follows an eighth of the way per frame) */
	if (cut)
		dtm_kf = kf_q;
	else
		dtm_kf = (u32)((s32)dtm_kf + ((s32)kf_q - (s32)dtm_kf) / 8);
	if (cut) {
		dtm_s = pk_q;
		dtm_cuts++;
	} else if (pk_q > dtm_s) {
		dtm_s += ((pk_q - dtm_s) * min(READ_ONCE(dtm_rise) * clamp(READ_ONCE(dtm_speed), 25u, 400u) / 100, 16u) + 15) / 16;
	} else {
		dtm_s -= ((dtm_s - pk_q) * min(READ_ONCE(dtm_fall) * clamp(READ_ONCE(dtm_speed), 25u, 400u) / 100, 256u)) / 256;
	}
	dtm_frames++;
	dtm_peak = dtm_nits(pk_q);
	dtm_smooth = dtm_nits(dtm_s);
	if (!DTM_MAPS(dtm_on))
		return;	/* measuring only */
	if (dtm_on == 5) {
		/* the Dolby core has already brought the scene down to its own HDR10 target */
		u32 src = dtm_pq_from_lin(dtm_lin_from_nits(clamp(READ_ONCE(dtm_dv_src), 100u, 10000u)));

		dtm_curve(g, min(dtm_s, src), target);
	} else {
		dtm_curve(g, dtm_s, target);
	}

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

/* the film's own MaxFALL (its content light level SEI, on the base layer's frames only; 0: it has none, or not yet) */
static u32 dtm_src_fall;
module_param(dtm_src_fall, uint, 0444);
static struct delayed_work dtm_pkt_work;	/* (below: the HDR10 packet, sent again) */

/* decoder thread: a frame is ready (display order); only its description is taken here */
static int dtm_ready_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct vframe_s *vf = (const struct vframe_s *)regs->regs[1];
	const struct canvas_config_s *c0, *c1;
	struct dtm_desc *d;
	unsigned long flags;

	if (!vf)
		return 0;
	/* (the enhancement layer's frames have no light levels: a value stays until the next start) */
	if (vf->prop.master_display_colour.content_light_level.present_flag == 1) {
		u32 fall = vf->prop.master_display_colour.content_light_level.max_pic_average;

		if (fall && fall <= 10000 && fall != READ_ONCE(dtm_src_fall)) {
			WRITE_ONCE(dtm_src_fall, fall);
			if (READ_ONCE(dtm_on) == 3)
				schedule_delayed_work(&dtm_pkt_work, 0);
		}
	}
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
	d->fw = vf->compWidth ? vf->compWidth : vf->width;
	/* (signal_type: bit 24 colour description present, bits 0-7 matrix coefficients - 9/10 BT.2020; without one an
	 * HD picture is BT.709) */
	d->bt709 = (vf->signal_type >> 24 & 1) ? ((vf->signal_type & 0xff) != 9 && (vf->signal_type & 0xff) != 10)
					       : (vf->compHeight ? vf->compHeight : vf->height) <= 1088;
	spin_unlock_irqrestore(&dtm_ring_lock, flags);
	queue_work(dtm_wq, &dtm_work);
	return 0;
}
static struct kprobe dtm_ready_kp = { .symbol_name = "vdec_vframe_ready", .pre_handler = dtm_ready_pre };

static void dtm_cg_vsync(void);
static void dtm_put_gains_now(void);
static int dtm_regain_pending;		/* a control changed: the curve onto the stage in the next vsync (a paused film too) */

/* vsync: amvecm_matrix_process(vf, vf_rpt, ...) comes before the tone curve step */
static int dtm_shown_pre(struct kprobe *kp, struct pt_regs *regs)
{
	const struct vframe_s *vf = (const struct vframe_s *)regs->regs[0];
	int m = READ_ONCE(dtm_on);

	/* (every vsync, a paused film's too: amvecm asks our algorithm only for a new frame) */
	if (m == 1 || m == 3) {
		dtm_cg_vsync();
		if (READ_ONCE(dtm_regain_pending)) {
			WRITE_ONCE(dtm_regain_pending, 0);
			dtm_put_gains_now();
		}
	}

	if (!vf)
		vf = (const struct vframe_s *)regs->regs[1];
	if (vf)
		WRITE_ONCE(dtm_shown, vf->canvas0_config[0].phy_addr);
	return 0;
}
static struct kprobe dtm_shown_kp = { .symbol_name = "amvecm_matrix_process", .pre_handler = dtm_shown_pre };

static void dtm_osd_vsync(void);
static void dtm_stage_vsync(void);
/* the menus' planes (mode 3): 1 SDR -> HDR wanted, 0 bypass, -1 nothing; dtm_osd_have: what is set (dtm_osd_vsync) */
static int dtm_osd_want = -1, dtm_osd_have = -1;
/* mode 3's tables to write in the next vsync (VPP registers only go through amvecm's queue there) */
static int dtm_stage_pending;

#define DTM_NSLICE	4
static const u32 dtm_hdr2[DTM_NSLICE] = { 0x25a0, 0x26a0, 0x2ca0, 0x3ea0 };	/* VD1, its slices 1-3: HDR2_CTRL */

/* the chroma gain LUT (65 points over the stage's output Y / I): [base] (0x3ff = 1.0, as Amlogic writes its LUTs) times
 * the whitening: 1 up to dtm_cg_lo % of the range, then down to 1 - 0.85 * white / 100 at the top (a square ease) */
#define DTM_CG_N	65
/* (the whitening's range over the LUT's index, per cent: from dtm_cg_lo to dtm_cg_hi) */
static uint dtm_cg_lo = 35, dtm_cg_hi = 100;	/* (the index is the output's linear Y, 1.0 = the target: measured on the .60) */
module_param(dtm_cg_lo, uint, 0644);
module_param(dtm_cg_hi, uint, 0644);
static void dtm_cg_lut(u32 *lut, u32 base)
{
	int k, w = clamp(READ_ONCE(dtm_white), 0, 100);
	u32 lo = min(READ_ONCE(dtm_cg_lo), 99u), hi = clamp(READ_ONCE(dtm_cg_hi), lo + 1, 100u);

	for (k = 0; k < DTM_CG_N; k++) {
		u64 d = 65536;
		u32 kp = k * 100 / (DTM_CG_N - 1);

		if (w && kp > lo) {
			u64 t = ((u64)(min(kp, hi) - lo) << 16) / (hi - lo);

			d = 65536 - ((t * t) >> 16) * 85 * w / 10000;
		}
		lut[k] = (u32)((((u64)base + 1) * d >> 16) - 1);
	}
}

static void dtm_put_cg(u32 b, const u32 *lut)
{
	int k;

	VSYNC_WR_MPEG_REG(b + 0x22, 0);					/* CGAIN LUT address */
	for (k = 0; k < DTM_CG_N / 2; k++)
		VSYNC_WR_MPEG_REG(b + 0x23, (lut[2 * k + 1] << 16) | lut[2 * k]);
	VSYNC_WR_MPEG_REG(b + 0x23, lut[DTM_CG_N - 1]);
}

/* vsync (modes 1 and 3): the whitening on the HDR -> SDR stage's chroma gain, again after Amlogic's set-ups (they
 * switch the stage off: HDR_SDR has it off) and when the control changes; off again when it goes to 0 */
static void dtm_cg_vsync(void)
{
	static int gen = -1;
	static bool on;
	u32 lut[DTM_CG_N];
	int s, g = atomic_read(&dtm_par_gen);
	bool want = READ_ONCE(dtm_white) > 0;

	for (s = 0; s < DTM_NSLICE; s++) {
		u32 b = dtm_hdr2[s], c = aml_read_vcbus(b);

		if (s && !(c & BIT(13)))
			continue;
		if (want && (!(c & BIT(0)) || g != gen)) {
			dtm_cg_lut(lut, 0x3ff);
			dtm_put_cg(b, lut);
			VSYNC_WR_MPEG_REG_BITS(b + 0x25, 0x1000, 16, 13);	/* CGAIN_COEF1: 12-bit normalisation */
			VSYNC_WR_MPEG_REG_BITS(b, 0, 12, 1);
			VSYNC_WR_MPEG_REG_BITS(b, 1, 0, 1);
		} else if (!want && on && (c & BIT(0))) {
			VSYNC_WR_MPEG_REG_BITS(b, 0, 0, 1);
		}
	}
	gen = g;
	on = want;
}

static void dtm5_put_gains(int s, const u32 *g);
/* vsync (modes 1 and 3): the newest curve straight onto the HDR -> SDR stage's OOTF (a control changed) */
static void dtm_put_gains_now(void)
{
	u32 g[DTM_OE_X];
	unsigned long flags;
	int s;

	spin_lock_irqsave(&dtm_tag_lock, flags);
	if (dtm_newest_i < 0) {
		spin_unlock_irqrestore(&dtm_tag_lock, flags);
		return;
	}
	memcpy(g, dtm_tags[dtm_newest_i].gain, sizeof(g));
	spin_unlock_irqrestore(&dtm_tag_lock, flags);
	for (s = 0; s < DTM_NSLICE; s++) {
		u32 c = aml_read_vcbus(dtm_hdr2[s]);

		/* (only a stage tone mapping now: HDR -> SDR, its OOTF on) */
		if (!(c & BIT(13)) || !(c & BIT(2)))
			continue;
		dtm5_put_gains(s, g);
	}
}

/* amvecm, vsync: the gains for the frame going up */
static void dtm_alg(struct aml_tmo_reg_sw *reg, u32 *gain, int *hist)
{
	phys_addr_t key = READ_ONCE(dtm_shown);
	unsigned long flags;
	int i, use = -1;
	bool matched = false;

	dtm_calls++;
	/* (mode 3: its tables and the menus' planes in the vsync, where amvecm's register queue works) */
	dtm_stage_vsync();
	dtm_osd_vsync();
	dtm_cg_vsync();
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

/*
 * HDR10 output (mode 3, "dtm 3 <nits>"): the display path still converts HDR10 to SDR (the player has the box set
 * so), and our curve maps the scene into 0..<nits> as in mode 1; then the stage's output is turned back into HDR10:
 * its OETF table becomes PQ (the curve's full scale = <nits>), the gamut stage (BT.2020 -> 709) is switched off,
 * its output matrix is BT.2020's, the HDMI gets an HDR10 infoframe (PQ, BT.2020) and the menus' planes SDR -> HDR
 * instead of bypass. Amlogic writes its own tables at every HDR -> SDR setup: ours follow each of its writes
 * (kretprobes on s5_set_oetf_lut / s5_set_hdr_matrix) in the same vsync queue.
 */
#define HDR2_OETF_ADDR	0x20	/* from HDR2_CTRL */
#define HDR2_OETF_DATA	0x21
#define HDR2_MTXO	0x0e	/* MATRIXO_COEF00_01 .. COEF22: +0x0e .. +0x12 */
#define HDR_GAMUT_MTX_SEL	2
#define HDR_OUT_MTX_SEL		3
static const int dtm_mtxo2020[9] = { 230, 594, 52, -125, -323, 448, 448, -412, -36 };	/* 13-bit, Y x 219/256 */
static u32 dtm_oetf[DTM_OE_X];		/* 12-bit PQ codes on the OE x-grid, full scale = the target */
static ulong dtm_hdr_writes, dtm_osd_rw;
module_param(dtm_hdr_writes, ulong, 0444);
module_param(dtm_osd_rw, ulong, 0444);
static enum hdr_process_sel (*dtm_hdr_func)(enum hdr_module_sel m, u32 sel, struct vinfo_s *vinfo,
					   struct matrix_s *gmt, enum vpp_index_e vpp);
static void dtm_pkt_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(dtm_pkt_work, dtm_pkt_fn);

static int dtm_slice(int module)
{
	switch (module) {
	case VD1_HDR: return 0;
	case S5_VD1_SLICE1: return 1;
	case S5_VD1_SLICE2: return 2;
	case S5_VD1_SLICE3: return 3;
	}
	return -1;
}

static void dtm_oetf_make(u32 target)
{
	int i;

	for (i = 0; i < DTM_OE_X; i++) {
		u64 lin = div_u64(dtm_x[i] * target, 10000);

		dtm_oetf[i] = (u32)(((u64)dtm_pq_from_lin(lin) * 4095 + 32768) >> 16);
	}
}

static void dtm_put_oetf(int s)
{
	u32 b = dtm_hdr2[s];
	int i;

	VSYNC_WR_MPEG_REG(b + HDR2_OETF_ADDR, 0);
	for (i = 0; i < DTM_OE_X / 2; i++)
		VSYNC_WR_MPEG_REG(b + HDR2_OETF_DATA, (dtm_oetf[2 * i + 1] << 16) | dtm_oetf[2 * i]);
	VSYNC_WR_MPEG_REG(b + HDR2_OETF_DATA, dtm_oetf[DTM_OE_X - 1]);
	dtm_hdr_writes++;
}

static void dtm_put_mtxo(int s)
{
	u32 b = dtm_hdr2[s] + HDR2_MTXO;
	const int *c = dtm_mtxo2020;

	VSYNC_WR_MPEG_REG(b, ((u32)c[0] << 16) | ((u32)c[1] & 0x1fff));
	VSYNC_WR_MPEG_REG(b + 1, ((u32)c[2] << 16) | ((u32)c[3] & 0x1fff));
	VSYNC_WR_MPEG_REG(b + 2, ((u32)c[4] << 16) | ((u32)c[5] & 0x1fff));
	VSYNC_WR_MPEG_REG(b + 3, ((u32)c[6] << 16) | ((u32)c[7] & 0x1fff));
	VSYNC_WR_MPEG_REG(b + 4, (u32)c[8] & 0x1fff);
}

/* (HDR2_CTRL bits 6-7: 1 gamut before the OOTF, 2 after, 0 none) */
static void dtm_put_gamut_off(int s)
{
	VSYNC_WR_MPEG_REG_BITS(dtm_hdr2[s], 0, 6, 2);
}

struct dtm_set_ent { int module; int sel; };

static int dtm_oetf_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	((struct dtm_set_ent *)ri->data)->module = (int)regs->regs[0];
	return 0;
}

static int dtm_oetf_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	int s = dtm_slice(((struct dtm_set_ent *)ri->data)->module);

	if (READ_ONCE(dtm_on) == 3 && s >= 0)
		dtm_put_oetf(s);
	return 0;
}

static int dtm_mtx_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct dtm_set_ent *e = (struct dtm_set_ent *)ri->data;

	e->module = (int)regs->regs[0];
	e->sel = (int)regs->regs[1];
	return 0;
}

static int dtm_mtx_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct dtm_set_ent *e = (struct dtm_set_ent *)ri->data;
	int s = dtm_slice(e->module);

	if (READ_ONCE(dtm_on) != 3 || s < 0)
		return 0;
	if (e->sel == HDR_GAMUT_MTX_SEL)
		dtm_put_gamut_off(s);
	else if (e->sel == HDR_OUT_MTX_SEL)
		dtm_put_mtxo(s);
	return 0;
}

static struct kretprobe dtm_oetf_rp = {
	.kp.symbol_name = "s5_set_oetf_lut", .entry_handler = dtm_oetf_entry, .handler = dtm_oetf_ret,
	.data_size = sizeof(struct dtm_set_ent), .maxactive = 8,
};
static struct kretprobe dtm_mtx_rp = {
	.kp.symbol_name = "s5_set_hdr_matrix", .entry_handler = dtm_mtx_entry, .handler = dtm_mtx_ret,
	.data_size = sizeof(struct dtm_set_ent), .maxactive = 8,
};

/* the menus' planes: SDR -> HDR instead of bypass while the output is HDR10 */
static int dtm_hf_pre(struct kprobe *kp, struct pt_regs *regs)
{
	int m = (int)regs->regs[0];
	u32 sel = (u32)regs->regs[1];

	if (READ_ONCE(dtm_osd_want) == 1 && (m == OSD1_HDR || m == OSD2_HDR || m == OSD3_HDR) && (sel & HDR_BYPASS)) {
		regs->regs[1] = (sel & (RGB_OSD | RGB_VDIN | FULL_VDIN)) | SDR_HDR;
		dtm_osd_rw++;
	}
	return 0;
}
static struct kprobe dtm_hf_kp = { .symbol_name = "hdr_func", .pre_handler = dtm_hf_pre };

/*
 * The menus' planes set up again by hdr_func's own run for them (CFI is permissive on these kernels) - only in the
 * vsync (dtm_alg), where amvecm's register queue (RDMA) takes writes: from a process every write failed with a
 * stack dump and left the planes' stage half set (2026-12-13)
 */
static void dtm_osd_setup(bool hdr)
{
	WRITE_ONCE(dtm_osd_want, hdr ? 1 : 0);
}

/* vsync (dtm_alg): mode 3's tables over the stage as it is when it starts */
static void dtm_stage_vsync(void)
{
	int s;

	if (!READ_ONCE(dtm_stage_pending) || READ_ONCE(dtm_on) != 3)
		return;
	WRITE_ONCE(dtm_stage_pending, 0);
	for (s = 0; s < DTM_NSLICE; s++) {
		/* (a slice not in use: its HDR2 stage off - bit 13, on in VD1's 0x205e under HDR -> SDR) */
		if (s && !(aml_read_vcbus(dtm_hdr2[s]) & BIT(13)))
			continue;
		dtm_put_oetf(s);
		dtm_put_gamut_off(s);
		dtm_put_mtxo(s);
	}
}

/* vsync (dtm_osd_ret, dtm_alg) */
static void dtm_osd_vsync(void)
{
	int want = READ_ONCE(dtm_osd_want);
	struct vinfo_s *vi;
	u32 sel;

	if (want < 0 || want == dtm_osd_have || !dtm_hdr_func)
		return;
	vi = get_current_vinfo();
	/* (between two output modes: the next vsync with one) */
	if (!vi || vi->mode == VMODE_NULL || vi->mode == VMODE_INVALID)
		return;
	sel = (want ? SDR_HDR : HDR_BYPASS) | RGB_OSD;
	dtm_hdr_func(OSD1_HDR, sel, vi, NULL, VPP_TOP0);
	dtm_hdr_func(OSD3_HDR, sel, vi, NULL, VPP_TOP0);
	WRITE_ONCE(dtm_osd_have, want);
}

/*
 * The menus' planes follow amvecm_matrix_process, which the video driver runs in every vsync, with no video too:
 * dtm_alg only runs while an HDR picture is converted. A player stops its video before it closes /dev/dvfel, so the
 * bypass was never set and the menus stayed SDR -> HDR on an SDR output, hazy (2026-12-15, the .60). The probe
 * outlives mode 3 until the bypass is set (dtm_osd_done: an HDMI mode switch at the same moment stops the vsyncs).
 */
static int dtm_osd_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	dtm_osd_vsync();
	return 0;
}
static struct kretprobe dtm_osd_rp = { .kp.symbol_name = "amvecm_matrix_process", .handler = dtm_osd_ret, .maxactive = 4 };
static bool dtm_osd_rp_on;		/* dtm_lock */

/* dtm_lock held */
static int dtm_osd_probe(void)
{
	int ret;

	if (dtm_osd_rp_on)
		return 0;
	dtm_osd_rp.kp.addr = NULL;
	dtm_osd_rp.kp.flags = 0;
	ret = register_kretprobe(&dtm_osd_rp);
	dtm_osd_rp_on = !ret;
	return ret;
}

/* dtm_lock held, mode 3 off: the probe off once the planes are bypassed (false: not yet) */
static bool dtm_osd_done(void)
{
	if (!dtm_osd_rp_on)
		return true;
	if (READ_ONCE(dtm_osd_have) != 0)
		return false;
	WRITE_ONCE(dtm_osd_want, -1);
	unregister_kretprobe(&dtm_osd_rp);
	dtm_osd_rp_on = false;
	return true;
}

static void dtm_osd_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(dtm_osd_work, dtm_osd_fn);
static void dtm_osd_fn(struct work_struct *w)
{
	mutex_lock(&dtm_lock);
	/* (mode 3 again meanwhile: the probe is its) */
	if (dtm_on != 3) {
		if (dtm_osd_done())
			pr_info(DRV_NAME ": dtm: the menus' planes back to bypass\n");
		else
			schedule_delayed_work(&dtm_osd_work, msecs_to_jiffies(250));
	}
	mutex_unlock(&dtm_lock);
}

/* cat dtm_osd: wanted, set, and the menus' planes' HDR2_CTRL as the hardware holds it (S5: OSD1, OSD3) */
static int dtm_osd_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "want %d have %d probe %d ctrl %08x %08x\n", READ_ONCE(dtm_osd_want),
			 READ_ONCE(dtm_osd_have), dtm_osd_rp_on, aml_read_vcbus(0x6450), aml_read_vcbus(0x6c50));
}
static const struct kernel_param_ops dtm_osd_ops = { .get = dtm_osd_get };
module_param_cb(dtm_osd, &dtm_osd_ops, NULL, 0444);

/* the HDR10 infoframe: PQ, BT.2020, the target as the mastering peak and MaxCLL */
static struct master_display_info_s dtm_md_hdr;
static ulong dtm_pkt_rw;
module_param(dtm_pkt_rw, ulong, 0444);

static void dtm_md_make(u32 t)
{
	struct master_display_info_s *md = &dtm_md_hdr;

	memset(md, 0, sizeof(*md));
	md->present_flag = 1;
	md->features = (1u << 30) | (9u << 16) | (0x10u << 8) | 9u;	/* colorimetry 2020, BT.2020, PQ, 2020 NCL */
	md->primaries[0][0] = 8500;	/* G, B, R x / y, 50000 = 1 */
	md->primaries[0][1] = 39850;
	md->primaries[1][0] = 6550;
	md->primaries[1][1] = 2300;
	md->primaries[2][0] = 35400;
	md->primaries[2][1] = 14600;
	md->white_point[0] = 15635;
	md->white_point[1] = 16450;
	md->luminance[0] = t;
	md->luminance[1] = 50;		/* 0.005 nits */
	md->max_content = t;
	/* (the mapped film's average is never above its own; without this the display shows no MaxFALL, #275) */
	md->max_frame_average = min(READ_ONCE(dtm_src_fall), t);
}

/*
 * The HDMI driver's HDR packet (vout_device->fresh_tx_hdr_pkt): amvecm sends SDR's right after ours and again and
 * again (a converted picture, an HDR sink) - while mode 3 runs, every caller's packet is ours (kprobe at its address)
 */
static bool (*dtm_amdv_on)(void);
static int (*dtm_amdv_mode)(void);
static int dtm_pkt_pre(struct kprobe *kp, struct pt_regs *regs)
{
	int m = READ_ONCE(dtm_on);

	/* (mode 5: the Dolby driver's HDR10 packet, while its HDR10 output runs: our target as MaxCLL / mastering peak) */
	if (m == 3 || (m == 5 && dtm_amdv_on && dtm_amdv_on() && dtm_amdv_mode && dtm_amdv_mode() == 2)) {
		if (regs->regs[0] != (unsigned long)&dtm_md_hdr)
			dtm_pkt_rw++;
		WRITE_ONCE(dtm_md_hdr.max_frame_average, min(READ_ONCE(dtm_src_fall), dtm_md_hdr.max_content));
		regs->regs[0] = (unsigned long)&dtm_md_hdr;
	}
	return 0;
}
static struct kprobe dtm_pkt_kp = { .pre_handler = dtm_pkt_pre };
static bool dtm_pkt_on;

/* the HDR packet sent now: ours (HDR10), or SDR's again */
static void dtm_send_pkt(bool hdr)
{
	struct vinfo_s *vi = get_current_vinfo();
	struct master_display_info_s sdr = { .present_flag = 1, .features = (1u << 16) | (1u << 8) | 1u };

	if (!vi || !vi->vout_device || !vi->vout_device->fresh_tx_hdr_pkt)
		return;
	vi->vout_device->fresh_tx_hdr_pkt(hdr ? &dtm_md_hdr : &sdr);
}

static void dtm_pkt_fn(struct work_struct *w)
{
	if (READ_ONCE(dtm_on) == 3)
		dtm_send_pkt(true);
}

/*
 * SDR's packet again after mode 3, a few times: the player's end often switches the HDMI mode back to the desktop's
 * at the same moment, and a packet sent while it is between modes is lost - the TV stayed in HDR10 over the menus
 * (2026-12-13, the .60)
 */
static int dtm_sdr_tries;
static void dtm_sdr_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(dtm_sdr_work, dtm_sdr_fn);
static void dtm_sdr_fn(struct work_struct *w)
{
	static const unsigned int after_ms[] = { 500, 1000, 1500 };

	/*
	 * (no dtm_on check: the first run comes before dtm_stop clears it, and returning there ended the chain -
	 * the TV stayed in HDR10, 2026-12-13; a new mode 3 meanwhile replaces this packet with its own anyway)
	 */
	dtm_send_pkt(false);
	if (dtm_sdr_tries < ARRAY_SIZE(after_ms))
		schedule_delayed_work(&dtm_sdr_work, msecs_to_jiffies(after_ms[dtm_sdr_tries++]));
}

/* cat dtm_oetf_now: the VD1 OETF table as the hardware holds it (75 words read back), to check its scale */
static int dtm_oetf_now_get(char *buf, const struct kernel_param *kp)
{
	int len = 0, i;

	aml_write_vcbus(dtm_hdr2[0] + HDR2_OETF_ADDR, 0);
	for (i = 0; i < (DTM_OE_X + 1) / 2 && len < PAGE_SIZE - 16; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%08x%c", aml_read_vcbus(dtm_hdr2[0] + HDR2_OETF_DATA),
				 (i % 8) == 7 ? '\n' : ' ');
	return len + scnprintf(buf + len, PAGE_SIZE - len, "\n");
}
static const struct kernel_param_ops dtm_oetf_now_ops = { .get = dtm_oetf_now_get };
module_param_cb(dtm_oetf_now, &dtm_oetf_now_ops, NULL, 0400);

/*
 * cat dtm_stage_regs: VD1's HDR2 CTRL, its ADPS registers, the first / last words of its OETF and OOTF tables - to
 * see which chain the stage runs (HDR -> SDR: CTRL 0x205e here; a stage bypassed: e.g. 0x00010040 - an HDR_HDR
 * request on this 5.4 kernel left it so, 2026-12-13)
 */
#define HDR2_OGAIN_ADDR	0x26	/* from HDR2_CTRL */
#define HDR2_OGAIN_DATA	0x27
static int dtm_stage_regs_get(char *buf, const struct kernel_param *kp)
{
	u32 b = dtm_hdr2[0], w[75];
	int len, i;

	len = scnprintf(buf, PAGE_SIZE, "ctrl %08x adps %08x %08x %08x %08x %08x %08x %08x %08x\n",
			aml_read_vcbus(b), aml_read_vcbus(b + 0x28), aml_read_vcbus(b + 0x29), aml_read_vcbus(b + 0x2a),
			aml_read_vcbus(b + 0x2b), aml_read_vcbus(b + 0x2c), aml_read_vcbus(b + 0x2d), aml_read_vcbus(b + 0x2e),
			aml_read_vcbus(b + 0x2f));
	aml_write_vcbus(b + HDR2_OETF_ADDR, 0);
	for (i = 0; i < 75; i++)
		w[i] = aml_read_vcbus(b + HDR2_OETF_DATA);
	len += scnprintf(buf + len, PAGE_SIZE - len, "oetf %08x %08x %08x %08x .. %08x %08x %08x\n",
			 w[0], w[1], w[2], w[3], w[72], w[73], w[74]);
	aml_write_vcbus(b + HDR2_OGAIN_ADDR, 0);
	for (i = 0; i < 75; i++)
		w[i] = aml_read_vcbus(b + HDR2_OGAIN_DATA);
	len += scnprintf(buf + len, PAGE_SIZE - len, "ogain %08x %08x %08x %08x .. %08x %08x %08x\n",
			 w[0], w[1], w[2], w[3], w[72], w[73], w[74]);
	return len;
}
static const struct kernel_param_ops dtm_stage_regs_ops = { .get = dtm_stage_regs_get };
module_param_cb(dtm_stage_regs, &dtm_stage_regs_ops, NULL, 0400);

/*
 * Dolby Vision hybrid (mode 5, "dtm 5 <nits>"): the box's Dolby core maps the film (its own metadata) to its HDR10
 * output's target, and our curve maps that to the display's peak. Measured on the .60 (S928X, fw 261101, 12-13):
 *   - core1 works before the scaler; VD1's HDR2 stage comes after it and before the VPP output (its CRC changes with
 *     the stage, back to the same value with the stage bypassed); core3 then turns the IPT into the output.
 *   - the stage gets the Dolby core's IPT (10-bit in the VPP), and core3's d2c is Dolby's standard IPT -> L'M'S' (1.15).
 *     I is full range in every output: core3's ipt_scale 0xdb0 (HDR10 / SDR output) makes its OUTPUT limited. Until
 *     2026.12.24.1 the matrices took I as limited: black came out as 119 instead of 77 (10-bit), what is under 0.1 nit
 *     was lost in it, and the peak was 535 nits for 800 (#275; measured on the .189 with the VPP's pixel probe).
 *   - so the stage can run IPT -> L'M'S' (in matrix) -> PQ EOTF -> our gains (OOTF, max(L,M,S)) -> PQ OETF ->
 *     L'M'S' -> IPT (out matrix) and core3, core2 (the menus) and the HDMI format stay Dolby's.
 *   - L'M'S' -> IPT needs 4.455 / -4.851 in P's row, beyond the 13-bit (+-4) fields: the out matrix gives P / 2 and
 *     T / 2 (as Amlogic's own lms2ipt_ncl2020) and the chroma gain stage doubles both (flat LUT, its 12-bit
 *     normalisation); matrices only, this round trip read back within 1 / 255 of the stock picture.
 *   - core3's registers cannot be changed from outside (the driver's writes are inlined and ours are not latched).
 * Only while the Dolby core is on with HDR10 output (the Dune's "Dolby Vision -> HDR10" setting); otherwise nothing.
 */
#define DTM5_IN		0x02	/* MATRIXI_COEF00_01 .. */
#define DTM5_IOFF	0x0a	/* MATRIXI_OFFSET0_1, 2, PRE_OFFSET0_1, 2 */
#define DTM5_OOFF	0x16	/* MATRIXO_OFFSET0_1, 2, PRE_OFFSET0_1, 2 */
#define DTM5_CG_OFFT	0x1c
#define DTM5_CG_ADDR	0x22
#define DTM5_CG_DATA	0x23
#define DTM5_CG_COEF0	0x24
#define DTM5_CG_COEF1	0x25
#define DTM5_MI_EN	0x3b
#define DTM5_MO_EN	0x3c
#define DTM5_IN_SIG	((1024u << 16) | 100u)	/* our first in-matrix word: the stage is set up */
/* rows L', M', S'; columns I, P, T; 1024 = 1.0 */
static const int dtm5_mi[9] = { 1024, 100, 210, 1024, -117, 136, 1024, 33, -692 };
/* rows I, P / 2, T / 2 */
static const int dtm5_mo[9] = { 410, 409, 205, 2283, -2486, 203, 413, 183, -596 };
static ulong dtm5_setups, dtm5_gain_writes, dtm5_idle;
module_param(dtm5_setups, ulong, 0444);
module_param(dtm5_gain_writes, ulong, 0444);
module_param(dtm5_idle, ulong, 0444);	/* vsyncs with no Dolby HDR10 output */
static int (*dtm_slice_mode)(void);
static int dtm5_restore;		/* stop: the stage back to bypass in the next vsync (1 asked, 2 done) */
static int dtm5_force;			/* start: the stage set up in the next vsync whatever it holds (a new target) */
static u32 dtm5_gain[DTM_OE_X], dtm5_last[DTM_OE_X];

/*
 * The scene peak from the film's own level 1 (RPU) instead of our base layer measurement (a player's choice: "dtmp l1 0/1";
 * before 2026.12.14.2 the measurement most likely read the FEL's enhancement layer - a scene at 147
 * nits that L1 put at 391, 12-13): the Dolby library's read_md(?, md) gets the frame's DM metadata - source min / max
 * PQ big-endian at +64 / +66, the number of extension blocks at +70, then the blocks (length 4 bytes big-endian,
 * level 1 byte, payload; level 1: min, max, avg PQ, 12-bit big-endian). Checked on the .60 against libvlc's own RPU
 * reading of the same frame (12 / 2559 / 1229). It is called in the vsync for the frame going up.
 */
static int dtm_l1_use = 1;		/* 0: the measurement as in modes 1 and 3 */
module_param(dtm_l1_use, int, 0644);
static uint dtm_l1;			/* nits: the last L1 max read */
module_param(dtm_l1, uint, 0444);
static uint dtm5_src;			/* nits: the source peak of the curve on screen (L1 or measured, capped) */
module_param(dtm5_src, uint, 0444);
static ulong dtm5_l1_curves;		/* curves made from L1 */
module_param(dtm5_l1_curves, ulong, 0444);
static u32 dtm_l1_pq;			/* 12-bit PQ, 0: none */
static u64 dtm_l1_t;
static bool dtm_l1_kp_on;
#define DTM_MD_LEN	256

static int dtm_l1_pre(struct kprobe *kp, struct pt_regs *regs)
{
	u8 md[DTM_MD_LEN];
	u32 smax, off, n, i;

	if (READ_ONCE(dtm_on) != 5 || probe_kernel_read(md, (void *)regs->regs[1], sizeof(md)))
		return 0;
	smax = (md[66] << 8 | md[67]) & 0xfff;
	if (smax < 2081)	/* (not a DM metadata buffer, or a master under 100 nits) */
		return 0;
	n = md[70];
	for (i = 0, off = 71; i < n && off + 5 <= DTM_MD_LEN; i++) {
		u32 len = (u32)md[off] << 24 | md[off + 1] << 16 | md[off + 2] << 8 | md[off + 3];
		u8 level = md[off + 4];

		if (len > DTM_MD_LEN)
			return 0;
		if (level == 1 && len >= 6 && off + 11 <= DTM_MD_LEN) {
			u32 mx = (md[off + 7] << 8 | md[off + 8]) & 0xfff;

			if (mx) {
				WRITE_ONCE(dtm_l1_pq, mx);
				WRITE_ONCE(dtm_l1_t, ktime_get_ns());
			}
			return 0;
		}
		off += 5 + len;
	}
	return 0;
}
static struct kprobe dtm_l1_kp = { .symbol_name = "read_md", .pre_handler = dtm_l1_pre };

/* vsync: the curve from the frame's L1 (true: [g] filled) */
static bool dtm5_l1_gains(u32 *g, u32 target)
{
	static u32 q_last, t_last;
	static int gen_last = -1;
	static u32 g_last[DTM_OE_X];
	u32 l1 = READ_ONCE(dtm_l1_pq), q, src;

	if (!READ_ONCE(dtm_l1_use) || !l1 || ktime_get_ns() - READ_ONCE(dtm_l1_t) > DTM_STALE_NS)
		return false;
	q = (u32)(((u64)l1 * 65535 + 2047) / 4095);
	src = dtm_pq_from_lin(dtm_lin_from_nits(clamp(READ_ONCE(dtm_dv_src), 100u, 10000u)));
	q = min(q, src);
	if (q != q_last || target != t_last || atomic_read(&dtm_par_gen) != gen_last) {
		dtm_curve(g_last, q, target);
		q_last = q;
		t_last = target;
		gen_last = atomic_read(&dtm_par_gen);
		dtm_l1 = dtm_nits(l1 << 4);
		dtm5_src = dtm_nits(q);
		dtm5_l1_curves++;
	}
	memcpy(g, g_last, sizeof(g_last));
	return true;
}

static void dtm5_put_mtx(u32 a, const int *c)
{
	VSYNC_WR_MPEG_REG(a, ((u32)(c[0] & 0x1fff) << 16) | (c[1] & 0x1fff));
	VSYNC_WR_MPEG_REG(a + 1, ((u32)(c[2] & 0x1fff) << 16) | (c[3] & 0x1fff));
	VSYNC_WR_MPEG_REG(a + 2, ((u32)(c[4] & 0x1fff) << 16) | (c[5] & 0x1fff));
	VSYNC_WR_MPEG_REG(a + 3, ((u32)(c[6] & 0x1fff) << 16) | (c[7] & 0x1fff));
	VSYNC_WR_MPEG_REG(a + 4, c[8] & 0x1fff);
}

/* VD1 and the slices in use (S5: 1, 2 or 4) */
static int dtm5_nslice(void)
{
	int m = dtm_slice_mode ? dtm_slice_mode() : 0;	/* enum: VD1_1SLICE 0, VD1_2SLICE 1, VD1_4SLICE 2 */

	return m == 2 ? 4 : m == 1 ? 2 : 1;
}

static void dtm5_put_gains(int s, const u32 *g)
{
	u32 b = dtm_hdr2[s];
	int i;

	VSYNC_WR_MPEG_REG(b + HDR2_OGAIN_ADDR, 0);
	for (i = 0; i < DTM_OE_X / 2; i++)
		VSYNC_WR_MPEG_REG(b + HDR2_OGAIN_DATA, (g[2 * i + 1] << 16) | g[2 * i]);
	VSYNC_WR_MPEG_REG(b + HDR2_OGAIN_DATA, g[DTM_OE_X - 1]);
}

/* the stage set up for the IPT round trip: Amlogic's HDR -> SDR chain (PQ EOTF, the OOTF index), then ours over it */
static void dtm5_setup(int n)
{
	struct vinfo_s *vi = get_current_vinfo();
	static const enum hdr_module_sel mod[DTM_NSLICE] = { VD1_HDR, S5_VD1_SLICE1, S5_VD1_SLICE2, S5_VD1_SLICE3 };
	int s;

	for (s = 0; s < n; s++) {
		u32 b = dtm_hdr2[s];

		dtm_hdr_func(mod[s], HDR_SDR, vi, NULL, VPP_TOP0);
		dtm5_put_mtx(b + DTM5_IN, dtm5_mi);
		VSYNC_WR_MPEG_REG(b + DTM5_IOFF, 0);
		VSYNC_WR_MPEG_REG(b + DTM5_IOFF + 1, 0);
		VSYNC_WR_MPEG_REG(b + DTM5_IOFF + 2, -512 & 0x1fff);	/* I 0, P -512 */
		VSYNC_WR_MPEG_REG(b + DTM5_IOFF + 3, -512 & 0x1fff);
		VSYNC_WR_MPEG_REG(b + DTM5_MI_EN, 1);
		dtm_put_oetf(s);
		dtm_put_gamut_off(s);
		dtm5_put_mtx(b + HDR2_MTXO, dtm5_mo);
		VSYNC_WR_MPEG_REG(b + DTM5_OOFF, 512);			/* I 0, P 512 */
		VSYNC_WR_MPEG_REG(b + DTM5_OOFF + 1, 512);
		VSYNC_WR_MPEG_REG(b + DTM5_OOFF + 2, 0);
		VSYNC_WR_MPEG_REG(b + DTM5_OOFF + 3, 0);
		VSYNC_WR_MPEG_REG(b + DTM5_MO_EN, 1);
		/* chroma gain x2 on P / 2, T / 2 (index: I's row; 0x3ff = 1.0 as Amlogic writes its LUTs; 12-bit norm.) */
		VSYNC_WR_MPEG_REG(b + DTM5_CG_OFFT, (512 << 16) | 512);
		VSYNC_WR_MPEG_REG(b + DTM5_CG_COEF0, ((409 << 2) << 16) | (410 << 2));
		VSYNC_WR_MPEG_REG(b + DTM5_CG_COEF1, (0x1000 << 16) | (205 << 2));
		{
			u32 lut[DTM_CG_N];

			/* (2.0 for P / 2, T / 2, times the whitening) */
			dtm_cg_lut(lut, 0x7ff);
			dtm_put_cg(b, lut);
		}
		VSYNC_WR_MPEG_REG_BITS(b, 0, 12, 1);	/* chroma gain indexed by "Y" (here I) */
		VSYNC_WR_MPEG_REG_BITS(b, 1, 0, 1);	/* chroma gain on */
		dtm5_put_gains(s, dtm5_gain);
	}
	dtm5_setups++;
}

/*
 * The Dolby core's SDR white (nits): what core 3 makes SDR full scale of, whatever the core's target. The target is not
 * it - with the PQ table aimed at the raised target (4000) the TV's picture was blown out (the user, 12-18). "dtmp sdrw"
 */
static uint dtm5_sdr_white = 100;
module_param(dtm5_sdr_white, uint, 0644);

/*
 * The PQ table's full scale (nits) in mode 5: HDR10 output the target (our curve's top is the screen's peak); SDR output
 * the Dolby core's SDR white times the curve's full scale over the target (dtm_norm), at most 10000
 */
static u32 dtm5_scale(void)
{
	u32 t = clamp(READ_ONCE(dtm_target), 100u, 10000u);

	if (!READ_ONCE(dtm5_sdr))
		return t;
	return clamp(clamp(READ_ONCE(dtm5_sdr_white), 10u, 10000u) * dtm_norm(t) / t, 10u, 10000u);
}

/* the output's kind or the Dolby core's target changed: the PQ table, the curve (L1's too) and the stage again */
static void dtm5_retarget_fn(struct work_struct *w)
{
	mutex_lock(&dtm_lock);
	if (dtm_on == 5) {
		dtm_oetf_make(dtm5_scale());
		dtm_curve(dtm5_gain, dtm_pq_from_lin(dtm_lin_from_nits(clamp(READ_ONCE(dtm_dv_src), 100u, 10000u))),
			  READ_ONCE(dtm_target));
		atomic_inc(&dtm_par_gen);
		WRITE_ONCE(dtm5_force, 1);
		pr_info(DRV_NAME ": dtm 5: %s output, the Dolby core's target %u nits, PQ table to %u nits (SDR white %u)\n",
			READ_ONCE(dtm5_sdr) ? "SDR" : "HDR10", dtm_dv_src, dtm5_scale(), dtm5_sdr_white);
	}
	mutex_unlock(&dtm_lock);
}
static DECLARE_WORK(dtm5_retarget_work, dtm5_retarget_fn);

/* vsync, after amvecm's step: the stage kept ours, the gains of the frame going up */
static int dtm5_vs_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	static int nslice_set;
	phys_addr_t key = READ_ONCE(dtm_shown);
	unsigned long flags;
	int s, n, om, use = -1;

	if (READ_ONCE(dtm5_restore)) {
		struct vinfo_s *vi = get_current_vinfo();
		static const enum hdr_module_sel mod[DTM_NSLICE] = { VD1_HDR, S5_VD1_SLICE1, S5_VD1_SLICE2, S5_VD1_SLICE3 };

		/* (2: done - nothing more until the probe is gone: the next vsync would set the stage up again) */
		if (READ_ONCE(dtm5_restore) == 2)
			return 0;
		for (s = 0; s < max(nslice_set, 1); s++)
			if (aml_read_vcbus(dtm_hdr2[s] + DTM5_IN) == DTM5_IN_SIG)
				dtm_hdr_func(mod[s], HDR_BYPASS, vi, NULL, VPP_TOP0);
		nslice_set = 0;
		WRITE_ONCE(dtm5_restore, 2);
		return 0;
	}
	if (READ_ONCE(dtm_on) != 5 || !dtm_hdr_func)
		return 0;
	/* AMDV_OUTPUT_MODE_HDR10 2, SDR10 3, SDR8 4 */
	om = (dtm_amdv_on && dtm_amdv_on() && dtm_amdv_mode) ? dtm_amdv_mode() : -1;
	if (om < 2 || om > 4) {
		dtm5_idle++;
		return 0;
	}
	/* (the output's kind changed: the PQ table's scale and the curve follow, dtm5_retarget) */
	if ((om != 2) != READ_ONCE(dtm5_sdr)) {
		WRITE_ONCE(dtm5_sdr, om != 2);
		schedule_work(&dtm5_retarget_work);
		dtm5_idle++;
		return 0;
	}
	/* the gains of the frame on screen (else the newest ones) */
	spin_lock_irqsave(&dtm_tag_lock, flags);
	for (s = 0; s < DTM_TAGS && key; s++)
		if (dtm_tags[s].used && dtm_tags[s].key == key) {
			use = s;
			break;
		}
	if (use >= 0)
		dtm_matched++;
	else if (dtm_newest_i >= 0 && ktime_get_ns() - dtm_tags[dtm_newest_i].t < DTM_STALE_NS) {
		use = dtm_newest_i;
		dtm_newest++;
	}
	if (use >= 0)
		memcpy(dtm5_gain, dtm_tags[use].gain, sizeof(dtm5_gain));
	spin_unlock_irqrestore(&dtm_tag_lock, flags);
	/* (the film's own L1 first, where it has one) */
	dtm5_l1_gains(dtm5_gain, clamp(READ_ONCE(dtm_target), 100u, 10000u));
	dtm_calls++;
	n = dtm5_nslice();
	/* the Dolby driver and amvecm put the stage back to bypass at their own set-ups: ours again whenever it is not */
	if (READ_ONCE(dtm5_force) || n != nslice_set || aml_read_vcbus(dtm_hdr2[0] + DTM5_IN) != DTM5_IN_SIG) {
		WRITE_ONCE(dtm5_force, 0);
		dtm5_setup(n);
		nslice_set = n;
		memcpy(dtm5_last, dtm5_gain, sizeof(dtm5_last));
		return 0;
	}
	/* (the whitening changed: the chroma gain LUT again) */
	{
		static int cg_gen = -1;
		int g = atomic_read(&dtm_par_gen);

		if (g != cg_gen) {
			u32 lut[DTM_CG_N];

			dtm_cg_lut(lut, 0x7ff);
			for (s = 0; s < n; s++)
				dtm_put_cg(dtm_hdr2[s], lut);
			cg_gen = g;
		}
	}
	if (!memcmp(dtm5_last, dtm5_gain, sizeof(dtm5_last)))
		return 0;
	for (s = 0; s < n; s++)
		dtm5_put_gains(s, dtm5_gain);
	memcpy(dtm5_last, dtm5_gain, sizeof(dtm5_last));
	dtm5_gain_writes++;
	return 0;
}
static struct kretprobe dtm5_vs_rp = { .kp.symbol_name = "amvecm_matrix_process", .handler = dtm5_vs_ret, .maxactive = 4 };

/* dtm_lock held */
static int dtm5_on(void)
{
	u32 t = clamp(READ_ONCE(dtm_target), 100u, 10000u);
	int ret;

	dtm_hdr_func = (void *)kallsyms_lookup_name("hdr_func");
	dtm_amdv_on = (void *)kallsyms_lookup_name("is_amdv_on");
	dtm_amdv_mode = (void *)kallsyms_lookup_name("get_amdv_target_mode");
	dtm_slice_mode = (void *)kallsyms_lookup_name("get_s5_slice_mode");
	if (!dtm_hdr_func || !dtm_amdv_on || !dtm_amdv_mode)
		return -ENOENT;
	dtm5_sdr = 0;
	dtm_oetf_make(t);
	/* until the first measurement: the curve from the Dolby target to ours */
	dtm_curve(dtm5_gain, dtm_pq_from_lin(dtm_lin_from_nits(clamp(READ_ONCE(dtm_dv_src), 100u, 10000u))), t);
	dtm5_restore = 0;
	dtm5_force = 1;
	dtm5_setups = dtm5_gain_writes = dtm5_idle = 0;
	dtm_md_make(t);
	{
		struct vinfo_s *vi = get_current_vinfo();

		dtm_pkt_kp.addr = (vi && vi->vout_device) ? (kprobe_opcode_t *)vi->vout_device->fresh_tx_hdr_pkt : NULL;
		dtm_pkt_kp.symbol_name = NULL;
		dtm_pkt_kp.flags = 0;
		dtm_pkt_on = dtm_pkt_kp.addr && !register_kprobe(&dtm_pkt_kp);
	}
	dtm_l1_pq = 0;
	dtm_l1 = dtm5_src = 0;
	dtm5_l1_curves = 0;
	dtm_l1_kp.addr = NULL;
	dtm_l1_kp.flags = 0;
	dtm_l1_kp_on = !register_kprobe(&dtm_l1_kp);
	if (!dtm_l1_kp_on)
		pr_warn(DRV_NAME ": dtm 5: no probe on the Dolby library's read_md: the base layer measured instead of L1\n");
	dtm5_vs_rp.kp.addr = NULL;
	dtm5_vs_rp.kp.flags = 0;
	ret = register_kretprobe(&dtm5_vs_rp);
	if (ret && dtm_pkt_on) {
		unregister_kprobe(&dtm_pkt_kp);
		dtm_pkt_on = false;
	}
	if (ret && dtm_l1_kp_on) {
		unregister_kprobe(&dtm_l1_kp);
		dtm_l1_kp_on = false;
	}
	return ret;
}

static void dtm5_off(void)
{
	int i;

	/* the stage back to bypass in a vsync (a stopped video: amvecm's next set-up does it) */
	WRITE_ONCE(dtm5_restore, 1);
	for (i = 0; i < 10 && READ_ONCE(dtm5_restore) != 2; i++)
		msleep(20);
	unregister_kretprobe(&dtm5_vs_rp);
	/* (dtm5_retarget_work not waited for: dtm_lock is held, the work takes it - and finds mode 5 off) */
	if (dtm_l1_kp_on) {
		unregister_kprobe(&dtm_l1_kp);
		dtm_l1_kp_on = false;
	}
	if (dtm_pkt_on) {
		unregister_kprobe(&dtm_pkt_kp);
		dtm_pkt_on = false;
	}
	pr_info(DRV_NAME ": dtm 5 off: %lu set-ups, %lu gain writes (%lu curves from L1), %lu vsyncs without Dolby HDR10%s\n",
		dtm5_setups, dtm5_gain_writes, dtm5_l1_curves, dtm5_idle, dtm5_restore == 2 ? "" : ", stage left to amvecm");
}

/*
 * HDR10+ films (modes 1 and 3) from their HDR10 base, as any HDR10 film (Tesseract VP's way): with HDR10+ content
 * amvecm runs HDR10P_SDR and gives the OOTF its own curve from the dynamic metadata in hdr10_plus_process_update (our
 * algorithm is never asked: 0 calls on the .60, 12-13). After that, in the same vsync queue: our gains, and ADPS_ALPHA1
 * as HDR_SDR has it (0x0a6a0400 here; HDR10P_SDR's 0x062a0400 - its shifts - is the stage's only other difference,
 * read back on the .60). Mode 3's tables and the menus' planes are driven from here too (dtm_alg's job otherwise).
 */
#define HDR2_ADPS_ALPHA1	0x2a
#define DTM_ADPS_ALPHA1_HDR	0x0a6a0400
static ulong dtm_h10p_calls, dtm_h10p_writes;
module_param(dtm_h10p_calls, ulong, 0444);
module_param(dtm_h10p_writes, ulong, 0444);
static int dtm_h10p_use = 1;		/* 0: amvecm's own HDR10+ curve left */
module_param(dtm_h10p_use, int, 0644);

static int dtm_h10p_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	phys_addr_t key = READ_ONCE(dtm_shown);
	u32 g[DTM_OE_X];
	unsigned long flags;
	int i, s, use = -1, m = READ_ONCE(dtm_on);

	dtm_h10p_calls++;
	if ((m != 1 && m != 3) || !READ_ONCE(dtm_h10p_use))
		return 0;
	dtm_stage_vsync();
	dtm_osd_vsync();
	dtm_cg_vsync();
	spin_lock_irqsave(&dtm_tag_lock, flags);
	for (i = 0; i < DTM_TAGS && key; i++)
		if (dtm_tags[i].used && dtm_tags[i].key == key) {
			use = i;
			dtm_matched++;
			break;
		}
	if (use < 0 && dtm_newest_i >= 0 && ktime_get_ns() - dtm_tags[dtm_newest_i].t < DTM_STALE_NS) {
		use = dtm_newest_i;
		dtm_newest++;
	}
	if (use >= 0)
		memcpy(g, dtm_tags[use].gain, sizeof(g));
	spin_unlock_irqrestore(&dtm_tag_lock, flags);
	dtm_calls++;
	if (use < 0) {
		dtm_stock++;
		return 0;	/* (nothing measured: amvecm's HDR10+ curve stays) */
	}
	for (s = 0; s < DTM_NSLICE; s++) {
		if (s && !(aml_read_vcbus(dtm_hdr2[s]) & BIT(13)))
			continue;
		VSYNC_WR_MPEG_REG(dtm_hdr2[s] + HDR2_ADPS_ALPHA1, DTM_ADPS_ALPHA1_HDR);
		dtm5_put_gains(s, g);
	}
	dtm_h10p_writes++;
	return 0;
}
static struct kretprobe dtm_h10p_rp = { .kp.symbol_name = "hdr10_plus_process_update", .handler = dtm_h10p_ret, .maxactive = 4 };
static bool dtm_h10p_on;

/* dtm_lock held: mode 3's own parts on / off */
static int dtm_hdr_on(void)
{
	int ret;

	dtm_oetf_make(clamp(READ_ONCE(dtm_target), 100u, 10000u));
	dtm_hdr_func = (void *)kallsyms_lookup_name("hdr_func");
	dtm_oetf_rp.kp.addr = NULL;
	dtm_oetf_rp.kp.flags = 0;
	dtm_mtx_rp.kp.addr = NULL;
	dtm_mtx_rp.kp.flags = 0;
	dtm_hf_kp.addr = NULL;
	dtm_hf_kp.flags = 0;
	ret = register_kretprobe(&dtm_oetf_rp);
	if (ret)
		return ret;
	ret = register_kretprobe(&dtm_mtx_rp);
	if (ret)
		goto no_mtx;
	ret = register_kprobe(&dtm_hf_kp);
	if (ret)
		goto no_hf;
	ret = dtm_osd_probe();
	if (ret)
		goto no_osd;
	/* the HDMI driver's HDR packet function, by its address (two drivers have a hdmitx_set_drm_pkt) */
	dtm_md_make(clamp(READ_ONCE(dtm_target), 100u, 10000u));
	{
		struct vinfo_s *vi = get_current_vinfo();

		dtm_pkt_kp.addr = (vi && vi->vout_device) ? (kprobe_opcode_t *)vi->vout_device->fresh_tx_hdr_pkt : NULL;
		dtm_pkt_kp.symbol_name = NULL;
		dtm_pkt_kp.flags = 0;
		dtm_pkt_on = dtm_pkt_kp.addr && !register_kprobe(&dtm_pkt_kp);
		if (!dtm_pkt_on)
			pr_warn(DRV_NAME ": dtm: no probe on the HDMI's HDR packet: SDR's may come back\n");
	}
	/* the stage as it is now: in the next vsync (dtm_alg; Amlogic's later setups bring their writes, ours follow) */
	WRITE_ONCE(dtm_stage_pending, 1);
	dtm_osd_have = -1;
	dtm_osd_setup(true);	/* (applied by the next vsync's dtm_osd_ret) */
	schedule_delayed_work(&dtm_pkt_work, 0);
	return 0;
no_osd:
	unregister_kprobe(&dtm_hf_kp);
no_hf:
	unregister_kretprobe(&dtm_mtx_rp);
no_mtx:
	unregister_kretprobe(&dtm_oetf_rp);
	return ret;
}

static void dtm_hdr_off(void)
{
	cancel_delayed_work_sync(&dtm_pkt_work);
	if (dtm_pkt_on) {
		unregister_kprobe(&dtm_pkt_kp);
		dtm_pkt_on = false;
	}
	unregister_kprobe(&dtm_hf_kp);
	unregister_kretprobe(&dtm_mtx_rp);
	unregister_kretprobe(&dtm_oetf_rp);
	/* (the menus' planes: our bypass still due - the probe stays until it is set) */
	if (!dtm_osd_done())
		schedule_delayed_work(&dtm_osd_work, msecs_to_jiffies(100));
	/* SDR's packet now and again 0.5, 1.5, 3 s later (dtm_sdr_fn; dtm_on is not 3 any more by then) */
	dtm_sdr_tries = 0;
	schedule_delayed_work(&dtm_sdr_work, 0);
}

/* dtm_lock held */
static void dtm_stop(void)
{
	if (!dtm_on)
		return;
	if (dtm_on == 3 && dtm_osd_rp_on) {
		int i;

		/* the menus' planes back to bypass in the next vsync, video or not (dtm_osd_ret) */
		dtm_osd_setup(false);
		for (i = 0; i < 12 && READ_ONCE(dtm_osd_have) != 0; i++)
			msleep(10);
		if (READ_ONCE(dtm_osd_have) != 0)
			pr_info(DRV_NAME ": dtm: no vsync now, the menus' planes' bypass set in the next one\n");
	}
	if (DTM_MAPS(dtm_on)) {
		if (dtm_reg && READ_ONCE(dtm_reg->pre_hdr10_tmo_alg) == dtm_alg)
			WRITE_ONCE(dtm_reg->pre_hdr10_tmo_alg, dtm_stock_alg);
		if (dtm_h10p_on) {
			unregister_kretprobe(&dtm_h10p_rp);
			dtm_h10p_on = false;
		}
		msleep(50);	/* a call already running ends within a vsync */
		unregister_kprobe(&dtm_shown_kp);
	}
	if (dtm_on == 3)
		dtm_hdr_off();
	if (dtm_on == 5)
		dtm5_off();
	unregister_kprobe(&dtm_ready_kp);
	flush_workqueue(dtm_wq);
	dtm_on = 0;
	pr_info(DRV_NAME ": dtm off after %lu frames (shown %lu: matched %lu, newest %lu, stock %lu)\n",
		dtm_frames, dtm_calls, dtm_matched, dtm_newest, dtm_stock);
}

/* dtm_lock held; mode 1 tone mapping, 2 measuring only, 3 tone mapping with HDR10 output */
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
	dtm_maxw = 0;
	WRITE_ONCE(dtm_src_fall, 0);
	dtm_frames = dtm_cuts = dtm_skipped = dtm_dropped = 0;
	dtm_calls = dtm_matched = dtm_newest = dtm_stock = 0;
	dtm_shown = 0;
	/* both kprobes can be registered again after an unregister */
	dtm_ready_kp.addr = NULL;
	dtm_ready_kp.flags = 0;
	dtm_shown_kp.addr = NULL;
	dtm_shown_kp.flags = 0;
	memset(dtm_hist, 0, sizeof(dtm_hist));
	memset(dtm_rgb, 0, sizeof(dtm_rgb));
	memset(dtm_tone, 0, sizeof(dtm_tone));
	memset(dtm_fh, 0, sizeof(dtm_fh));
	dtm_fh_n = dtm_fl_q = dtm_floor_mn = 0;
	dtm_fl_acc = 0;
	dtm_peak = dtm_smooth = dtm_avg = 0;
	if (DTM_MAPS(mode)) {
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
		if (DTM_MAPS(mode))
			unregister_kprobe(&dtm_shown_kp);
		pr_warn(DRV_NAME ": dtm: no kprobe on vdec_vframe_ready (%d)\n", ret);
		return ret;
	}
	if (mode == 2) {
		pr_info(DRV_NAME ": dtm measuring only\n");
		return 0;
	}
	if (mode == 5) {
		ret = dtm5_on();
		if (ret) {
			pr_warn(DRV_NAME ": dtm: no Dolby Vision hybrid (%d)\n", ret);
			dtm_on = 2;	/* (dtm_stop: the probes off, nothing of mode 3's or 5's) */
			unregister_kprobe(&dtm_shown_kp);
			dtm_stop();
			return ret;
		}
		pr_info(DRV_NAME ": dtm on, target %u nits, after the Dolby core's HDR10 output (its target %u nits)\n",
			dtm_target, dtm_dv_src);
		return 0;
	}
	dtm_stock_alg = READ_ONCE(dtm_reg->pre_hdr10_tmo_alg);
	if (dtm_stock_alg == dtm_alg)
		dtm_stock_alg = NULL;
	WRITE_ONCE(dtm_reg->pre_hdr10_tmo_alg, dtm_alg);
	dtm_h10p_calls = dtm_h10p_writes = 0;
	dtm_h10p_rp.kp.addr = NULL;
	dtm_h10p_rp.kp.flags = 0;
	dtm_h10p_on = !register_kretprobe(&dtm_h10p_rp);
	if (!dtm_h10p_on)
		pr_warn(DRV_NAME ": dtm: no probe on hdr10_plus_process_update: HDR10+ keeps amvecm's curve\n");
	if (mode == 3) {
		ret = dtm_hdr_on();
		if (ret) {
			pr_warn(DRV_NAME ": dtm: no HDR10 output (%d)\n", ret);
			dtm_on = 1;
			dtm_stop();
			return ret;
		}
	}
	pr_info(DRV_NAME ": dtm on, target %u nits, %s output (stock algorithm %ps)\n", dtm_target,
		mode == 3 ? "HDR10" : "SDR", dtm_stock_alg);
	return 0;
}

/* dtm_lock held: the curve made again from the last smoothed peak, for the frame on screen (a control changed) */
static void dtm_regain(void)
{
	u32 g[DTM_OE_X], t = clamp(READ_ONCE(dtm_target), 100u, 10000u), lw = dtm_s;
	unsigned long flags;
	int i;

	atomic_inc(&dtm_par_gen);
	if (!DTM_MAPS(dtm_on) || !lw)
		return;
	if (dtm_on == 5)
		lw = min(lw, dtm_pq_from_lin(dtm_lin_from_nits(clamp(READ_ONCE(dtm_dv_src), 100u, 10000u))));
	dtm_curve(g, lw, t);
	spin_lock_irqsave(&dtm_tag_lock, flags);
	if (dtm_newest_i >= 0) {
		i = dtm_tag_next++ % DTM_TAGS;
		dtm_tags[i].key = dtm_tags[dtm_newest_i].key;
		dtm_tags[i].t = ktime_get_ns();
		memcpy(dtm_tags[i].gain, g, sizeof(g));
		dtm_tags[i].used = true;
		dtm_newest_i = i;
	}
	spin_unlock_irqrestore(&dtm_tag_lock, flags);
	WRITE_ONCE(dtm_regain_pending, 1);
}

/* dtm_lock held: "dtmp <name> <value>" */
static int dtm_param(const char *name, int v)
{
	if (!strcmp(name, "target")) {
		if (v < 100 || v > 10000)
			return -EINVAL;
		WRITE_ONCE(dtm_target, v);
		if (dtm_on == 3 || dtm_on == 5) {
			/* (the PQ OETF's full scale and the HDR10 packet follow the target) */
			dtm_oetf_make(dtm_on == 5 ? dtm5_scale() : v);
			dtm_md_make(v);
			if (dtm_on == 3)
				WRITE_ONCE(dtm_stage_pending, 1);
			else
				WRITE_ONCE(dtm5_force, 1);
			if (dtm_on == 3)
				schedule_delayed_work(&dtm_pkt_work, 0);
		}
	} else if (!strcmp(name, "knee") || !strcmp(name, "shadow")) {
		if (v < -50 || v > 50)
			return -EINVAL;
		WRITE_ONCE(*(name[0] == 'k' ? &dtm_knee : &dtm_shadow), v);
	} else if (!strcmp(name, "white")) {
		if (v < 0 || v > 100)
			return -EINVAL;
		WRITE_ONCE(dtm_white, v);
	} else if (!strcmp(name, "peak")) {
		if (v < 990 || v > 1000)
			return -EINVAL;
		WRITE_ONCE(dtm_peak_permille, v);
	} else if (!strcmp(name, "l1")) {
		/* a Dolby Vision film's scene peak (mode 5): 1 its RPU's L1, 0 our measurement of the base layer */
		if (v < 0 || v > 1)
			return -EINVAL;
		WRITE_ONCE(dtm_l1_use, v);
		WRITE_ONCE(dtm5_force, 1);
	} else if (!strcmp(name, "dvsrc")) {
		/*
		 * mode 5: the Dolby core's own target (nits) for the output, as the player set it (amdv_target_max) - the scene
		 * peak's ceiling, and with SDR output the white the PQ table aims at
		 */
		if (v < 100 || v > 10000)
			return -EINVAL;
		WRITE_ONCE(dtm_dv_src, v);
		if (dtm_on == 5)
			schedule_work(&dtm5_retarget_work);
	} else if (!strcmp(name, "sdrw")) {
		/* mode 5, SDR output: the Dolby core's SDR white (dtm5_sdr_white) */
		if (v < 10 || v > 10000)
			return -EINVAL;
		WRITE_ONCE(dtm5_sdr_white, v);
		if (dtm_on == 5)
			schedule_work(&dtm5_retarget_work);
	} else if (!strcmp(name, "speed")) {
		if (v < 25 || v > 400)
			return -EINVAL;
		WRITE_ONCE(dtm_speed, v);
	} else {
		return -EINVAL;
	}
	dtm_regain();
	return 0;
}

/*
 * /dev/dvfel write: "dtm 1 <target nits>" (SDR out), "dtm 3 <target nits>" (HDR10 out), "dtm 5 <target nits>" (Dolby
 * Vision via the Dolby core's HDR10 output), "dtm 2" (measuring only) or "dtm 0"
 */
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
	if (!strncmp(buf, "dtmp ", 5)) {
		char name[12];
		int v;

		if (sscanf(buf, "dtmp %11s %d", name, &v) != 2)
			return -EINVAL;
		mutex_lock(&dtm_lock);
		ret = dtm_param(name, v);
		mutex_unlock(&dtm_lock);
		return ret ? ret : len;
	}
	n = sscanf(buf, "dtm %d %u", &on, &nits);
	if (n < 1 || on < 0 || on > 5 || on == 4 || (DTM_MAPS(on) && (n < 2 || nits < 100 || nits > 10000)))
		return -EINVAL;
	mutex_lock(&dtm_lock);
	if (on) {
		if (DTM_MAPS(on))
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
	/* (the works must not outlive the module: SDR's packet once more now if one was still due) */
	cancel_delayed_work_sync(&dtm_pkt_work);
	cancel_delayed_work_sync(&dtm_osd_work);
	cancel_work_sync(&dtm5_retarget_work);
	mutex_lock(&dtm_lock);
	if (!dtm_osd_done()) {
		msleep(100);
		if (!dtm_osd_done()) {
			unregister_kretprobe(&dtm_osd_rp);
			dtm_osd_rp_on = false;
		}
	}
	mutex_unlock(&dtm_lock);
	if (cancel_delayed_work_sync(&dtm_sdr_work))
		dtm_send_pkt(false);
	if (dtm_wq)
		destroy_workqueue(dtm_wq);
}
