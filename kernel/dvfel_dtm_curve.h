/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dvfel_dtm_curve.h: the tone curve of dvfel's dynamic tone mapping as Amlogic OOTF gains, integer only (kernel and host test).
 *
 * Amlogic's HDR -> SDR stage (am_hdr10_tm.c): 149 gains on a linear-light x-grid where 0xffffffff = 10000 nits;
 * output y = x * gain / 64, where y = 0xffffffff is the SDR full scale; the stock linear part is
 * gain = 10000 * 64 / P, i.e. P nits -> SDR 1.0. Gains are clamped to 64..4095.
 *
 * Our curve: ITU-R BT.2390 EETF in the PQ domain from the scene peak Lw (source) to P (target), black 0:
 *   E1 = PQ(L) / PQ(Lw), maxLum = PQ(P) / PQ(Lw), KS = 1.5 maxLum - 0.5,
 *   E2 = E1 below KS, Hermite spline from KS to (1, maxLum) above; Lout = PQ^-1(E2 PQ(Lw)).
 * With Lw <= P it is the stock straight line (nothing compressed), clipped at P.
 * PQ values are Q16 (65536 = 1.0).
 */
#ifndef DVFEL_DTM_CURVE_H
#define DVFEL_DTM_CURVE_H

#define DTM_OE_X	149
#define DTM_GAIN_ONE	64
#define DTM_GAIN_MAX	4095
#define DTM_LIN_MAX	0xffffffffULL

/* Amlogic's gen_oe_x_val() */
static inline void dtm_gen_oe_x(u64 *x)
{
	int i, j, n = 0;

	x[0] = 0;
	for (i = 1; i < 8; i++)
		x[++n] = 1ULL << ((i - 1) + 4);
	for (j = 11; j < 20; j++)
		for (i = 0; i < 4; i++)
			x[++n] = (1ULL << (j - 2)) * i + (1ULL << j);
	for (j = 20; j < 31; j++)
		for (i = 0; i < 8; i++)
			x[++n] = (1ULL << (j - 3)) * i + (1ULL << j);
	for (i = 0; i < 16; i++)
		x[++n] = (1ULL << 27) * i + (1ULL << 31);
	x[DTM_OE_X - 1] = DTM_LIN_MAX;
}

/* linear (0xffffffff = 10000 nits) from PQ Q16 */
static inline u64 dtm_lin_from_pq(u32 q)
{
	u32 k, f;

	if (q >= 65536)
		return invpq[4096];
	k = q >> 4;
	f = q & 15;
	return invpq[k] + (((u64)(invpq[k + 1] - invpq[k]) * f) >> 4);
}

/* PQ Q16 from linear */
static inline u32 dtm_pq_from_lin(u64 v)
{
	u32 lo = 0, hi = 4096, mid, span;

	if (v >= invpq[4096])
		return 65536;
	while (hi - lo > 1) {
		mid = (lo + hi) / 2;
		if (invpq[mid] <= v)
			lo = mid;
		else
			hi = mid;
	}
	span = invpq[hi] - invpq[lo];
	return (lo << 4) + (span ? (u32)(((v - invpq[lo]) << 4) / span) : 0);
}

static inline u64 dtm_lin_from_nits(u32 nits)
{
	return nits >= 10000 ? DTM_LIN_MAX : (DTM_LIN_MAX * nits + 5000) / 10000;
}

/* the shadow control's reach: below this PQ (Q16, ~10 nits) */
#define DTM_SHADOW_PQ	19661

/*
 * gains for scene peak lw_q (PQ Q16) and target P nits; pqx[] = PQ Q16 of the x-grid, x[] = the grid.
 * knee (-50..50): the knee start moved - up towards the top (more of the picture 1:1, a later and harder roll-off)
 * or down towards black (an earlier, softer one); shadow (-50..50): the picture below ~10 nits lifted or deepened,
 * by up to that many percent at black, fading out towards 10 nits. ksf (PQ Q16, 0: none): the knee start at least
 * there - the scene's bulk kept 1:1 (its histogram's 98 %, smoothed), up to 90 % of the target. Returns KS (Q16).
 * A knee above BT.2390's (1.5 * maxlum - 0.5) would make the spline overshoot the target and clip the highlights above:
 * its slope at the knee is then cut to 3 * (maxlum - KS) / (1 - KS) (Fritsch-Carlson: monotonic, the top reached at
 * the peak, a harder roll-off instead of a clip). fl_q (PQ Q16, 0: none): a raised black floor (a film mastered with
 * its black above 0) taken off by fl_pct %: below it fully, fading out (squared) up to 3x its PQ.
 */
static inline u32 dtm_gains_n(u32 *gain, const u64 *x, const u32 *pqx, u32 lw_q, u32 p_nits, u32 n_nits, int knee,
			      int shadow, u32 ksf, u32 fl_q, u32 fl_pct)
{
	u32 p_q = dtm_pq_from_lin(dtm_lin_from_nits(p_nits));
	s64 maxlum, ks, e1, e2, t, t2, t3, h00, h10, h01, m0;
	u64 lout, y, g, fl_lin = 0;
	int i;

	/* the black floor taken off: fl_pct % of it, below it fully, fading out up to 3x its PQ */
	if (fl_q && fl_pct)
		fl_lin = dtm_lin_from_pq(fl_q) * min(fl_pct, 100u) / 100;
	if (lw_q <= p_q)
		lw_q = p_q;
	maxlum = ((s64)p_q << 16) / lw_q;
	ks = (3 * maxlum) / 2 - 32768;
	if (ks < 0)
		ks = 0;
	if (ksf && maxlum < 65536) {
		s64 f = ((s64)ksf << 16) / lw_q, cap = maxlum * 90 / 100;

		if (f > cap)
			f = cap;
		if (f > ks)
			ks = f;
	}
	knee = clamp(knee, -50, 50);
	if (ks < 65536) {
		if (knee > 0)
			ks += (65536 - ks) * knee / 100;
		else if (knee < 0)
			ks = ks * (100 + knee) / 100;
	}
	/* the knee's tangent: 1 (C1) where it can be, else the largest without overshoot */
	m0 = 65536 - ks;
	if (ks < 65536 && 3 * (maxlum - ks) < 65536 - ks)
		m0 = 3 * (maxlum - ks);
	if (m0 < 0)
		m0 = 0;
	for (i = 0; i < DTM_OE_X; i++) {
		if (!x[i]) {
			g = (u64)10000 * DTM_GAIN_ONE / n_nits;
			goto put;
		}
		e1 = ((s64)pqx[i] << 16) / lw_q;
		if (e1 >= 65536) {
			e2 = maxlum;
		} else if (e1 < ks || ks >= 65536) {
			e2 = e1;
		} else {
			t = ((e1 - ks) << 16) / (65536 - ks);
			t2 = (t * t) >> 16;
			t3 = (t2 * t) >> 16;
			h00 = 2 * t3 - 3 * t2 + 65536;
			h10 = t3 - 2 * t2 + t;
			h01 = -2 * t3 + 3 * t2;
			e2 = (h00 * ks + h10 * m0 + h01 * maxlum) >> 16;
		}
		if (e2 < 0)
			e2 = 0;
		lout = dtm_lin_from_pq((u32)((e2 * lw_q) >> 16));
		if (fl_lin && pqx[i] < 3 * fl_q) {
			u64 s = pqx[i] <= fl_q ? 65536 : (u64)(3 * fl_q - pqx[i]) * 65536 / (2 * fl_q);
			u64 cut = (fl_lin * ((s * s) >> 16)) >> 16;

			lout = lout > cut ? lout - cut : 0;
		}
		/* y in SDR full scale: Lout / N (N = P but for dtm_gains_n's callers) */
		y = lout * 10000 / n_nits;
		if (shadow && pqx[i] < DTM_SHADOW_PQ) {
			s64 w = ((s64)(DTM_SHADOW_PQ - pqx[i]) << 16) / DTM_SHADOW_PQ;

			w = (w * w) >> 16;
			y = (u64)((s64)y * (65536 + clamp(shadow, -50, 50) * w / 100) >> 16);
		}
		if (y > DTM_LIN_MAX)
			y = DTM_LIN_MAX;
		/* rounded up: never below the curve, so the top stays at full scale (the stage clips there) */
		g = (y * DTM_GAIN_ONE + x[i] - 1) / x[i];
put:
		if (g < DTM_GAIN_ONE)
			g = DTM_GAIN_ONE;
		if (g > DTM_GAIN_MAX)
			g = DTM_GAIN_MAX;
		gain[i] = (u32)g;
	}
	return (u32)ks;
}

/*
 * The output's full scale N apart from the target P (dtm_gains_n): y = Lout / N, the curve still to P. A gain of more
 * than 4095 / 64 (a target under ~157 nits: SDR white) is out of the stage's range - the Dolby Vision hybrid's SDR output
 * takes the curve on a larger full scale and its PQ table makes up for it (dvfel_dtm.c)
 */
static inline u32 dtm_gains(u32 *gain, const u64 *x, const u32 *pqx, u32 lw_q, u32 p_nits, int knee, int shadow,
			    u32 ksf, u32 fl_q, u32 fl_pct)
{
	return dtm_gains_n(gain, x, pqx, lw_q, p_nits, p_nits, knee, shadow, ksf, fl_q, fl_pct);
}

#endif
