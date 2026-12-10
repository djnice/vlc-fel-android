/* SPDX-License-Identifier: GPL-2.0-or-later WITH Linux-syscall-note */
/* Copyright (C) 2026 djnice <djnice@freemail.hu> */
/*
 * The /dev/dvfel interface of the Zidoo firmwares' aml_dvfel module (Z9X 8K,
 * S928X, Android 11): the dvfel module's ioctls 1-4 unchanged (dvfel_uapi.h:
 * REG_BUFS, WAIT_JOB, JOB_DONE, UNREG_BUFS), its own from 5 on. Written from
 * the module's behaviour (dvfel/zidoo/re/kernel-protocol.md); replace with the
 * firmware's own header once its source is published. Never mix the numbers
 * 5-9 with the ones of dvfel_uapi.h (same nr, other sizes).
 *
 * Flow: open, QUERY_CAPS, REG_BUFS (exactly 2 buffer sets; the EL ones half
 * the size), ARM_V4L2: the next V4L2 HEVC decoder that starts (the Dolby
 * Vision MediaCodec decoder OMX.amlogic.dolby-vision.dvhe.decoder.awesome2)
 * binds to the session. Its frames come as jobs (WAIT_JOB, pts_us = the
 * MediaCodec presentation time, vendor.media.mediahal.videodec.usepts=1),
 * the EL access units go in as bitstream (EL_CONTROL op 0), the kernel
 * decodes them in hardware into el[buf]. The compositor writes out[buf]; the
 * kernel shows it. A session ends with DISARM (which unregisters as well).
 */
#ifndef DVFEL_ZIDOO_UAPI_H
#define DVFEL_ZIDOO_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#include "dvfel_uapi.h"

/* QUERY_CAPS: 12 words */
struct dvfel_zidoo_caps {
	__u32 version;		/* 1 */
	__u32 features;		/* DVFEL_ZCAP_* */
	__u32 max_width;	/* 3840 */
	__u32 max_height;	/* 2160 */
	__u32 max_bufs;		/* 4 */
	__u32 w5;		/* 1 */
	__u32 align;		/* 64 */
	__u32 session_gen;
	__u32 registered;
	__u32 vfm_active;
	__s32 decoder;		/* bound decoder path, -1: none */
	__u32 state;		/* DVFEL_ZSTATE_* */
};

#define DVFEL_ZCAP_BASE		0x000f
#define DVFEL_ZCAP_V4L2		0x0070	/* the V4L2 transport, BEGIN_EXECUTE */
#define DVFEL_ZCAP_HW_EL	0x0180	/* hardware EL decoding (EL_CONTROL) */
#define DVFEL_ZCAP_SKIP		0x1000	/* JOB_DONE status 2 */

#define DVFEL_ZSTATE_ARMED	(1 << 0)
#define DVFEL_ZSTATE_FATAL	(1 << 1)
#define DVFEL_ZSTATE_DISARMED	(1 << 2)
#define DVFEL_ZSTATE_BOUND	(1 << 3)

/* ARM_V4L2 / DISARM: {generation, flags} */
struct dvfel_zidoo_session {
	__u32 gen;		/* ARM: out (in 0); DISARM: in */
	__u32 flags;		/* ARM: in, DVFEL_ZARM_*; DISARM: 0 */
};

#define DVFEL_ZARM_PREPARED	0x01	/* jobs come PREPARED: BEGIN_EXECUTE before the GPU work */
#define DVFEL_ZARM_HW_EL	0x02	/* the EL decoded by the kernel (EL buffers registered) */
#define DVFEL_ZARM_EL_OPTIONAL	0x04	/* the EL may fail or be disabled, the base layer goes on (needs 0x01) */
#define DVFEL_ZARM_SPARSE	0x08	/* EL_CONTROL ops 8 and 16 (needs 0x02 | 0x04) */
#define DVFEL_ZARM_QUALITY	0x10	/* EL quality in the job flags (needs 0x02) */
#define DVFEL_ZARM_SKIP		0x20	/* JOB_DONE status 2 (needs 0x01) */

/* WAIT_JOB (struct dvfel_job) flags of this module */
#define DVFEL_ZJOB_NEW_STREAM	(1 << 0)
#define DVFEL_ZJOB_EL		(1 << 1)	/* el[buf] holds the EL picture */
#define DVFEL_ZJOB_EL_MISSING	(1 << 2)	/* no EL picture for this frame */
#define DVFEL_ZJOB_QUALITY	(1 << 3)
#define DVFEL_ZJOB_APPROX	(1 << 4)	/* the EL picture's references approximated */

/* JOB_DONE status: 0 composed, 1 passthrough (dvfel_uapi.h), 2 skip */
#define DVFEL_ZDONE_SKIP	2

/* BEGIN_EXECUTE: within 1 s of the job's post; JOB_DONE then within gpu_timeout_ms */
struct dvfel_zidoo_begin {
	__u32 gen;		/* session generation */
	__u32 id;		/* job id */
};

struct dvfel_zidoo_el {
	__u32 gen;		/* session generation */
	__u32 op;		/* DVFEL_ZEL_* */
	__s64 value;		/* op 0: pts_us; 2, 8, 16: pts_us; else 0 */
	__u64 data;		/* op 0: the access unit (Annex-B, single layer HEVC) */
	__u32 size;		/* op 0: 1 .. 4 MiB */
	__u32 au_id;		/* op 0: >= 1, counting up */
};

#define DVFEL_ZEL_AU		0	/* -EPIPE: EL disabled, -EAGAIN: disabling, -ERANGE: below the floor */
#define DVFEL_ZEL_EOS		1
#define DVFEL_ZEL_FLOOR		2	/* preroll floor */
#define DVFEL_ZEL_DISABLE	4	/* -EAGAIN while EL pictures are in use: retry */
#define DVFEL_ZEL_NO_EL		8	/* the frame at value has no EL (sparse) */
#define DVFEL_ZEL_RESYNC	16	/* EL decoder restarted at the floor value (> the last), AU ids from 1 */

#define DVFEL_ZIOC_QUERY_CAPS	_IOR(DVFEL_IOC_MAGIC, 5, struct dvfel_zidoo_caps)
#define DVFEL_ZIOC_ARM_V4L2	_IOWR(DVFEL_IOC_MAGIC, 8, struct dvfel_zidoo_session)
#define DVFEL_ZIOC_DISARM	_IOW(DVFEL_IOC_MAGIC, 7, struct dvfel_zidoo_session)
#define DVFEL_ZIOC_BEGIN	_IOW(DVFEL_IOC_MAGIC, 9, struct dvfel_zidoo_begin)
#define DVFEL_ZIOC_EL_CONTROL	_IOW(DVFEL_IOC_MAGIC, 10, struct dvfel_zidoo_el)

/* the EL buffers: exactly half the base layer in both directions */
#define DVFEL_ZIDOO_BUFS	2

#endif
