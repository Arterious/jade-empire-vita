#include <stdio.h>
#include <string.h>
#include <psp2/display.h>
#include <vitaGL.h>

#include "log.h"
#include "pacing.h"
#include "plat.h"
#include "prof.h"
#include "usercfg.h"

extern uint32_t vsync_interval;        /* vitaGL (vgl.c): refreshes each frame stays on screen at least */

#define FP_HIST 5                      /* on screen for 1, 2, 3, 4, 5 or more refreshes */
#define FP_TIMEOUT_US 250000

static int fp_active;                  /* FramePacing=1 and VSync=1 */
static plat_signal_t fp_signal;

/* display callback side */
static volatile uint32_t fp_flips;     /* frames put on screen */
static volatile uint32_t fp_waiting;   /* the game thread waits for fp_flips */
static volatile uint32_t fp_hist[FP_HIST];
static uint32_t fp_last_vcount;
static int fp_have_vcount;

/* game thread side */
static uint32_t fp_handed;             /* frames handed on */
static uint32_t fp_base;               /* fp_flips that are not frames handed on (resyncs) */
static uint32_t fp_waits, fp_wait_us, fp_wait_max_us, fp_resyncs;

/* report side */
static uint32_t fp_hist_prev[FP_HIST];
static uint32_t fp_flips_prev;

static void fp_display_cb(void *framebuf) {
	(void)framebuf;
	uint32_t vc = (uint32_t)sceDisplayGetVcount();
	if (fp_have_vcount) {
		uint32_t d = vc - fp_last_vcount;
		if (d >= 1)
			fp_hist[d > FP_HIST ? FP_HIST - 1 : d - 1]++;
	}
	fp_last_vcount = vc;
	fp_have_vcount = 1;
	__atomic_add_fetch(&fp_flips, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&fp_waiting, __ATOMIC_SEQ_CST))
		plat_signal_raise(&fp_signal);
}

void pacing_init(void) {
	int want = cfg_get_int("FramePacing", 1) != 0;
	int vsync = cfg_get_int("VSync", 1) != 0;
	vglSetDisplayCallback(fp_display_cb);
	if (want && !vsync) {
		log_printf("[pacing] FramePacing=1 needs VSync=1: off, the game's own 30 fps cap paces the frames");
		return;
	}
	if (!want) {
		log_printf("[pacing] off (FramePacing=0): the game's own 30 fps cap paces the frames");
		return;
	}
	if (plat_signal_init(&fp_signal, "je_pacing") != 0)
		log_printf("[pacing] no semaphore: the game thread checks the screen every 2 ms instead");
	fp_active = 1;
	vsync_interval = 2;
	log_printf("[pacing] on: every frame stays on screen for two refreshes (30 per second), the game's "
	           "30 fps cap is off and the game may be one frame ahead of the screen");
}

int pacing_on(void) {
	return fp_active;
}

void pacing_vsync(int interval) {
	if (!fp_active)
		return;
	if (interval == 0)
		log_printf("[pacing] the game turned vsync off: kept on, two refreshes a frame (frame pacing)");
	vsync_interval = 2;
}

void pacing_after_swap(void) {
	fp_handed++;
	if (!fp_active)
		return;
	uint32_t have = __atomic_load_n(&fp_flips, __ATOMIC_SEQ_CST) - fp_base;
	if ((int32_t)(have - fp_handed) > 0) {
		/* more frames on screen than handed on (after a resync) */
		fp_base += have - fp_handed;
		have = fp_handed;
	}
	uint32_t want = fp_handed - 1;      /* the frame before this one */
	if ((int32_t)(have - want) >= 0)
		return;

	uint8_t phase = g_phase;
	g_phase = PH_PACE;
	uint64_t t0 = plat_time_us();
	for (;;) {
		__atomic_store_n(&fp_waiting, 1, __ATOMIC_SEQ_CST);
		have = __atomic_load_n(&fp_flips, __ATOMIC_SEQ_CST) - fp_base;
		if ((int32_t)(have - want) >= 0)
			break;
		uint64_t now = plat_time_us();
		if (now - t0 >= FP_TIMEOUT_US) {
			fp_base = __atomic_load_n(&fp_flips, __ATOMIC_SEQ_CST) - want;
			if (fp_resyncs++ < 8)
				log_printf("[pacing] frame %u was not on screen after %u ms: counting from here",
				           want, (unsigned)((now - t0) / 1000));
			break;
		}
		if (fp_signal.id > 0)
			plat_signal_wait(&fp_signal, 20000);
		else
			plat_sleep_us(2000);
	}
	__atomic_store_n(&fp_waiting, 0, __ATOMIC_SEQ_CST);
	g_phase = phase;
	uint32_t us = (uint32_t)(plat_time_us() - t0);
	fp_waits++;
	fp_wait_us += us;
	if (us > fp_wait_max_us)
		fp_wait_max_us = us;
}

void pacing_report(void) {
	uint32_t h[FP_HIST], total = 0;
	for (int i = 0; i < FP_HIST; i++) {
		uint32_t v = fp_hist[i];
		h[i] = v - fp_hist_prev[i];
		fp_hist_prev[i] = v;
		total += h[i];
	}
	uint32_t flips = fp_flips;
	uint32_t shown = flips - fp_flips_prev;
	fp_flips_prev = flips;
	if (total == 0)
		return;

	char line[400];
	int len = snprintf(line, sizeof(line), "[prof] screen: %u frames shown, on screen for", shown);
	static const char *const names[FP_HIST] = { "1 refresh", "2 refreshes", "3 refreshes", "4 refreshes",
	                                            "5 or more" };
	int listed = 0;
	for (int i = 0; i < FP_HIST && len < (int)sizeof(line); i++) {
		if (h[i] == 0)
			continue;
		len += snprintf(line + len, sizeof(line) - len, "%s %s %u%%", listed ? "," : "", names[i],
		                (unsigned)((h[i] * 100 + total / 2) / total));
		listed++;
	}
	if (fp_active && len < (int)sizeof(line))
		len += snprintf(line + len, sizeof(line) - len,
		                " | pacing: the game thread waited for the screen %u times (%u ms, longest %u ms), %u resyncs so far",
		                fp_waits, fp_wait_us / 1000, fp_wait_max_us / 1000, fp_resyncs);
	fp_waits = fp_wait_us = fp_wait_max_us = 0;
	log_printf("%s", line);
}
