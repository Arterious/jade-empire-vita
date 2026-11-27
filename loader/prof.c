#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bionic.h"
#include "d3dq.h"
#include "directcall.h"
#include "gamepatch.h"
#include "gl_glue.h"
#include "heap.h"
#include "glthread.h"
#include "log.h"
#include "pf.h"
#include "plat.h"
#include "pacing.h"
#include "prof.h"
#include "so_util.h"
#include "usercfg.h"
#include "vitagl_je.h"

#define GL_HIST_SIZE     512
#define STAGE_COUNT      12
#define LOCK_SITES       16
#define NUM_STALL_STEPS  4
#define SOUND_COUNTERS   GP_NUM_COUNTERS

/* What the game thread does (written by the game thread, read by je_prof). */
volatile uint8_t g_phase;
volatile uint16_t g_glfn;
volatile uint8_t g_grass_gl;
volatile uint8_t g_particles_gl;
volatile uint32_t g_parts;
uint8_t g_part_depth[PART_COUNT];
static uint32_t part_hist[PART_COUNT], part_prev[PART_COUNT];
static const char *const part_names[PART_COUNT] = {
	"animation", "cloth", "objects", "AI", "combat", "models drawn", "rooms drawn", "D3D draws",
	"GL state sync", "shader sync", "vertex arrays",
};

static const char *const phase_names[PH_COUNT] = {
	"other game code", "game logic", "world render", "shadows", "GUI", "sound",
	"GL", "shader compile", "swap (GPU wait)", "game-thread sleep", "file read", "grass",
	"particles", "grass wind", "waiting for the GL thread", "waiting for the screen",
};

/* What vitaGL is doing inside a GL call (vgl_je_stage). */
static const char *const stage_names[STAGE_COUNT] = {
	"outside draws", "entry", "fragment program", "textures", "vertex setup",
	"vertex program", "uniforms", "streams", "indices", "GXM draw", "index scan",
	"vertex copy",
};

/* A frame that has taken this long (ms) is reported while it still runs. */
static const uint32_t stall_ms[NUM_STALL_STEPS] = { 100, 250, 500, 1000 };

/* Samples. phase_total counts for good, phase_window is emptied by every
 * frame (for the [slow] lines). */
static uint32_t phase_total[PH_COUNT];
static uint32_t phase_window[PH_COUNT];
static uint32_t grass_samples;               /* GL samples made for the grass */
static uint32_t particles_samples;           /* GL samples made for particles */
static uint32_t gl_hist[GL_HIST_SIZE];       /* GL samples per function */
static uint32_t stage_hist[STAGE_COUNT];     /* GL samples per vitaGL stage */
static uint32_t gl_run_max;                  /* longest run of samples in one GL function in this frame */
/* The GL thread (glthread.c): what it runs, sampled like the game thread. */
#define GT_SLOT_D3D    (GL_HIST_SIZE - 5)
#define GT_SLOT_SWAP   (GL_HIST_SIZE - 4)
#define GT_SLOT_CALL   (GL_HIST_SIZE - 3)
#define GT_SLOT_CHECK  (GL_HIST_SIZE - 2)
static uint32_t gt_hist[GL_HIST_SIZE];       /* GL thread samples per function */
static uint32_t gt_stage_hist[STAGE_COUNT];  /* ... per vitaGL stage */
static uint32_t gt_idle_samples, gt_all_samples;
static uint32_t gl_run_fn;

/* The game thread and the state of the function profiler. */
static int game_thread;                      /* thread id, 0 until the first frame */
static int pf_state;                         /* 0 not started, 1 running, 2 finished or not possible */
static uint32_t frames_by_kind[PF_KINDS];
static int profile_minutes;
static uint32_t frame_count;
static int input_kind = 2;                   /* 0 exploring or fighting by keyboard..., see prof_frame */

/* Lock waits of the game thread. */
static uint32_t text_start, text_end;        /* the game's code; text_end 1 when it was not found */
static uint32_t game_tp;                     /* TPIDRURO of the game thread */
static uint32_t core_base;
static uint32_t lock_total_us, lock_count, lock_longest_us;
static struct {
	uint32_t pc[3];                          /* return addresses of the callers, innermost first */
	uint32_t us;
	uint32_t count;
} lock_sites[LOCK_SITES];
static uint32_t lock_elsewhere_us;           /* waits that did not fit in the table */

/* [prof] report state, per 10 second window. */
static uint64_t window_start;
static uint32_t phase_snapshot[PH_COUNT];
static uint64_t prev_frame_time;
static uint32_t window_frames;
static uint32_t window_slowest_us;
static uint32_t frame_us[1024]; /* covers a ten-second window up to 102 fps */
static int compare_us(const void *a, const void *b) {
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return (x > y) - (x < y);
}
static uint64_t slow_last;                   /* start of the 10 s in which [slow] lines are limited */
static int slow_budget;
static uint32_t buckets[6];                  /* 30 fps, 24 to 30, 20 to 24, 15 to 20, 10 to 15, under 10 */
static uint32_t grass_prev, particles_prev;
static uint32_t heap_allocs_prev, heap_frees_prev;
static uint32_t sound_prev[SOUND_COUNTERS];
static uint32_t render_log_prev, fs_gone_prev;
static uint32_t tex_prev_a, tex_prev_b, tex_prev_c, tex_prev_d, tex_prev_e;

/* ---- [stall] ---- */

/* The frame is taking long: where is the game thread now? */
void stall_report(unsigned frame, unsigned ms, int phase) {
	char calls[700];
	const char *name, *sep, *detail;

	calls[0] = '\0';
	if (pf_active())
		pf_describe_stack(calls, sizeof(calls), 14);

	char gt_what[96];
	if ((unsigned)phase < PH_COUNT) {
		if (phase == PH_GL) {
			name = "GL";
			sep = " ";
			detail = gl_fn_name(g_glfn);
		} else if (phase == PH_GLWAIT && gt_on) {
			/* what the GL thread is doing meanwhile */
			uint32_t gfn = gt_cur_fn;
			uint32_t stage = vgl_je_stage;
			const char *st = stage < STAGE_COUNT ? stage_names[stage] : "?";
			if (gfn == 0xffff)
				snprintf(gt_what, sizeof(gt_what), "(the GL thread waits for work)");
			else if (gfn < GL_NUM_FUNCS)
				snprintf(gt_what, sizeof(gt_what), "(the GL thread is in %s, %s)", gl_fn_name(gfn), st);
			else if (gfn == GT_FN_SWAP)
				snprintf(gt_what, sizeof(gt_what), "(the GL thread is in the swap, %s)", st);
			else if (gfn == GT_FN_CALL)
				snprintf(gt_what, sizeof(gt_what), "(the GL thread runs a loader job)");
			else if (gfn == GT_FN_D3D)
				snprintf(gt_what, sizeof(gt_what), "(the GL thread runs the D3D layer, %s)", st);
			else
				snprintf(gt_what, sizeof(gt_what), "(the GL thread checks its state copy)");
			name = phase_names[phase];
			sep = " ";
			detail = gt_what;
		} else {
			name = phase_names[phase];
			sep = "";
			detail = "";
		}
	} else {
		name = "?";
		sep = "";
		detail = "";
	}
	log_printf("[stall] frame %u has taken %u ms so far: now in %s%s%s | last file %s%s%s",
	           frame, ms, name, sep, detail, log_last_file(),
	           calls[0] ? " | calls: " : "", calls);
}

/* ---- the sampling thread ---- */

static void prof_thread(void *arg) {
	(void)arg;
	uint64_t now = plat_time_us();
	uint64_t exploring_us = 0;      /* time while exploring or fighting */
	uint64_t next_write = 0;        /* next profile.txt */
	uint32_t run = 0;               /* samples in a row in the same GL function */
	uint32_t seen_frame = 0;
	uint32_t stall_step = 0;
	uint64_t frame_start = 0;
	uint32_t prev_fn = 0xffff;

	for (;;) {
		uint64_t before = now;
		plat_sleep_us(1000);

		uint32_t phase = g_phase;
		uint32_t fn;
		for (uint32_t parts = g_parts; parts; parts &= parts - 1)
			part_hist[__builtin_ctz(parts)]++;
		if (phase < PH_COUNT) {
			phase_total[phase]++;
			phase_window[phase]++;
			if (phase == PH_GL) {
				if (g_grass_gl)
					grass_samples++;
				else if (g_particles_gl)
					particles_samples++;
				fn = g_glfn;
				gl_hist[fn < GL_HIST_SIZE ? fn : GL_HIST_SIZE - 1]++;
				if (!gt_on) {
					uint32_t stage = vgl_je_stage;
					stage_hist[stage < STAGE_COUNT ? stage : 0]++;
				}
				run = (prev_fn == fn) ? run + 1 : 1;
				if (run > gl_run_max) {
					gl_run_max = run;
					gl_run_fn = fn;
				}
			} else {
				fn = 0xffff;
			}
		} else {
			fn = 0xffff;
		}
		/* the GL thread: vitaGL's stage byte is its own then */
		if (gt_on) {
			uint32_t gfn = gt_cur_fn;
			gt_all_samples++;
			if (gfn == 0xffff) {
				gt_idle_samples++;
			} else {
				uint32_t slot = gfn < GL_NUM_FUNCS ? gfn : gfn == GT_FN_SWAP ? GT_SLOT_SWAP :
				                gfn == GT_FN_CALL ? GT_SLOT_CALL : gfn == GT_FN_D3D ? GT_SLOT_D3D : GT_SLOT_CHECK;
				gt_hist[slot]++;
				uint32_t stage = vgl_je_stage;
				gt_stage_hist[stage < STAGE_COUNT ? stage : 0]++;
			}
		}
		now = plat_time_us();
		prev_fn = fn;

		if (game_thread == 0)
			continue;

		/* The function profiler: sample, write profile.txt every 10 s,
		 * stop after ProfileMinutes of exploring and fighting. */
		if (pf_state == 1) {
			int kind = input_kind;
			pf_sample(kind);
			if (kind < 2)
				exploring_us += now - before;
			if (next_write == 0)
				next_write = now + 10000000;
			if (now > next_write) {
				pf_write_profile((unsigned)(exploring_us / 1000000), frames_by_kind);
				next_write = now + 10000000;
			}
			if (profile_minutes > 0 && exploring_us >= (uint64_t)profile_minutes * 60000000) {
				pf_stop();
				pf_state = 2;
				dc_profile_done();
				pf_write_profile((unsigned)(exploring_us / 1000000), frames_by_kind);
				log_printf("[pf] %d minutes of play profiled: profile.txt is complete, the game runs without the profiler now",
				           profile_minutes);
			}
		}

		/* A frame that goes on and on is reported while it runs: after
		 * 100, 250, 500 and 1000 ms, and not more than 30 times a minute. */
		uint32_t frame = frame_count;
		if (seen_frame != frame) {
			stall_step = 0;
			seen_frame = frame;
			frame_start = now;
			continue;
		}
		if (stall_step < NUM_STALL_STEPS && frame > 300) {
			uint64_t taken = now - frame_start;
			if (taken >= (uint64_t)stall_ms[stall_step] * 1000) {
				static uint64_t last_report;
				static int budget;
				int report = 0;
				if (now - last_report < 60000001) {
					if (budget > 0) {
						budget--;
						report = 1;
					}
				} else {
					budget = 29;
					last_report = now;
					report = 1;
				}
				if (report)
					stall_report(frame + 1, (unsigned)(taken / 1000), (int)phase);
				stall_step++;
			}
		}
	}
}

/* ---- the GL time report ---- */

/* "[prof] GL time": which GL calls the game thread's GL samples were in, and
 * what vitaGL was doing in them. Empties the histograms. */
static void gl_time_report(void) {
	uint32_t hist[GL_HIST_SIZE];
	uint32_t stage[STAGE_COUNT];
	uint32_t total = 0, stage_total = 0;

	for (int i = 0; i < GL_HIST_SIZE; i++) {
		hist[i] = gl_hist[i];
		gl_hist[i] = 0;
		total += hist[i];
	}
	stage[0] = stage_hist[0];
	stage_hist[0] = 0;
	for (int i = 1; i < STAGE_COUNT; i++) {
		stage[i] = stage_hist[i];
		stage_hist[i] = 0;
		stage_total += stage[i];
	}
	if (total < 50)
		return;

	char line[700];
	uint32_t half = total >> 1;
	int len = snprintf(line, sizeof(line), "[prof] GL time (%u samples) by call:", total);

	/* The seven most frequent calls that still round to 1%. */
	uint32_t listed = 0;
	for (int n = 0; n < 7; n++) {
		int best = -1;
		for (int i = 0; i < GL_HIST_SIZE; i++) {
			if (hist[i] != 0 && (best == -1 || hist[i] > hist[best]))
				best = i;
		}
		if (best == -1 || hist[best] * 100 + half < total)
			break;
		len += snprintf(line + len, sizeof(line) - len, "%s %s %u%%", n == 0 ? "" : ",",
		                gl_fn_name(best), (hist[best] * 100 + half) / total);
		listed += hist[best];
		hist[best] = 0;
	}
	len += snprintf(line + len, sizeof(line) - len,
	                ", other calls %u%% | inside draw calls (%u%% of GL time):",
	                ((total - listed) * 100 + half) / total, (stage_total * 100 + half) / total);
	if (len < 0x294) {
		for (int i = 1; i < STAGE_COUNT; i++) {
			if (stage[i] != 0) {
				uint32_t pct = 0;
				if (stage_total != 0)
					pct = (stage[i] * 100 + (stage_total >> 1)) / stage_total;
				len += snprintf(line + len, sizeof(line) - len, " %s %u%%,", stage_names[i], pct);
			}
			if (len >= 0x294)
				break;
		}
	}
	if (line[len - 1] == ',')
		line[len - 1] = '\0';
	log_printf("%s", line);
}

/* "[prof] GL thread": how busy the GL thread was, with what, and what
 * vitaGL was doing in its draws. Empties the histograms. */
static void gt_time_report(void) {
	uint32_t all = gt_all_samples, idle = gt_idle_samples;
	gt_all_samples = gt_idle_samples = 0;
	uint32_t hist[GL_HIST_SIZE], stage[STAGE_COUNT];
	memcpy(hist, gt_hist, sizeof(hist));
	memset(gt_hist, 0, sizeof(gt_hist));
	memcpy(stage, gt_stage_hist, sizeof(stage));
	memset(gt_stage_hist, 0, sizeof(gt_stage_hist));
	if (all < 50)
		return;
	uint32_t busy = all - idle, stage_total = 0;
	for (int i = 1; i < STAGE_COUNT; i++)
		stage_total += stage[i];
	char line[700];
	int len = snprintf(line, sizeof(line), "[prof] GL thread (%u samples): busy %u%%", all, (busy * 100 + all / 2) / all);
	if (busy) {
		uint32_t half = busy >> 1, listed = 0;
		len += snprintf(line + len, sizeof(line) - len, " | of that:");
		for (int n = 0; n < 7; n++) {
			int best = -1;
			for (int i = 0; i < GL_HIST_SIZE; i++)
				if (hist[i] != 0 && (best == -1 || hist[i] > hist[best]))
					best = i;
			if (best == -1 || hist[best] * 100 + half < busy)
				break;
			const char *name = best == GT_SLOT_SWAP ? "swap" : best == GT_SLOT_CALL ? "loader work" :
			                   best == GT_SLOT_CHECK ? "answer checks" :
			                   best == GT_SLOT_D3D ? "D3D layer (Aspyr's code)" : gl_fn_name(best);
			len += snprintf(line + len, sizeof(line) - len, "%s %s %u%%", n == 0 ? "" : ",", name,
			                (hist[best] * 100 + half) / busy);
			listed += hist[best];
			hist[best] = 0;
		}
		len += snprintf(line + len, sizeof(line) - len, ", other %u%%", ((busy - listed) * 100 + half) / busy);
	}
	if (stage_total && len < 0x294) {
		len += snprintf(line + len, sizeof(line) - len, " | inside draw calls (%u%% of busy):",
		                busy ? (stage_total * 100 + busy / 2) / busy : 0);
		for (int i = 1; i < STAGE_COUNT && len < 0x294; i++)
			if (stage[i])
				len += snprintf(line + len, sizeof(line) - len, " %s %u%%,", stage_names[i],
				                (stage[i] * 100 + stage_total / 2) / stage_total);
		if (line[len - 1] == ',')
			line[len - 1] = '\0';
	}
	log_printf("%s", line);
}

/* ---- phase and lock hooks ---- */

/* Is `addr` a return address into the game's code, that is, does a call
 * instruction (BL, BLX immediate or BLX register) end right before it? */
static int is_return_address(uint32_t addr) {
	if ((addr & 1) && text_start + 4 <= addr && addr < text_end) {
		const uint16_t *hw = (const uint16_t *)(addr & ~1u);
		uint16_t second = hw[-1];
		if ((hw[-2] & 0xf800) == 0xf000 && (second & 0xc000) == 0xc000)
			return 1;
		return (second & 0xff87) == 0x4780;
	}
	return 0;
}

/* The game thread is the one whose TPIDRURO is the one noted on the first frame. */
int prof_track_locks(void) {
	uint32_t tp;

	if (game_tp == 0)
		return 0;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
	return game_tp == tp;
}

uint32_t prof_frame_count(void) {
	return frame_count;
}

int prof_phase_set(int phase) {
	if (game_thread != 0 && plat_thread_id() == game_thread) {
		uint8_t old = g_phase;
		g_phase = (uint8_t)phase;
		return old;
	}
	return -1;
}

void prof_start(void) {
	if (plat_thread_start("je_prof", prof_thread, NULL, 0x10000, 1) < 0)
		log_printf("[prof] sampling thread did not start");
}

/* Starts the function profiler on the game thread. */
void prof_start_pf(void) {
	if (pf_state != 0)
		return;
	if (game_thread == 0)
		game_thread = plat_thread_id();
	pf_start();
	pf_state = pf_active() ? 1 : 2;
}

void prof_lock_wait(void *lr, void *sp, uint32_t us) {
	if (text_end == 0) {
		text_end = 1;       /* not found: no address counts as game code */
		for (so_module_t *m = so_first(); m; m = m->next) {
			if (strstr(m->name, "JadeEmpireCore")) {
				text_start = m->text_base;
				text_end = m->text_base + m->text_size;
				core_base = m->base;
				break;
			}
		}
	}

	uint32_t found[3] = { 0, 0, 0 };
	int n = 0;
	if (is_return_address((uint32_t)lr)) {
		found[0] = (uint32_t)lr;
		n = 1;
	}
	const uint32_t *stack = (const uint32_t *)((uintptr_t)sp & ~3u);
	for (int i = 0; i < 0xc0 && n != 3; i++) {
		uint32_t word = stack[i];
		if (is_return_address(word) && (n == 0 || found[n - 1] != word))
			found[n++] = word;
	}

	lock_count++;
	lock_total_us += us;
	if (lock_longest_us < us)
		lock_longest_us = us;

	for (int i = 0; i < LOCK_SITES; i++) {
		if (lock_sites[i].count == 0) {
			memcpy(lock_sites[i].pc, found, sizeof(found));
			lock_sites[i].us = us;
			lock_sites[i].count = 1;
			return;
		}
		if (memcmp(lock_sites[i].pc, found, sizeof(found)) == 0) {
			lock_sites[i].us += us;
			lock_sites[i].count++;
			return;
		}
	}
	lock_elsewhere_us += us;
}

/* "[lock]": the lock waits of the last 10 seconds, the four worst sites. */
static void lock_report(void) {
	char line[700];
	int len = snprintf(line, sizeof(line),
	                   "[lock] the game thread waited %u ms for locks (%u waits, longest %u ms)",
	                   lock_total_us / 1000, lock_count, lock_longest_us / 1000);

	for (int n = 0; n < 4; n++) {
		int best = -1;
		for (int i = 0; i < LOCK_SITES; i++) {
			if (lock_sites[i].count != 0 && (best == -1 || lock_sites[i].us > lock_sites[best].us))
				best = i;
		}
		if (best == -1 || len > 0x25c)
			break;
		len += snprintf(line + len, sizeof(line) - len, "%s %u ms in %u %s",
		                n == 0 ? " |" : ";", lock_sites[best].us / 1000, lock_sites[best].count,
		                lock_sites[best].pc[0] != 0 ? "at" : "outside the game's code");
		for (int j = 0; j < 3 && lock_sites[best].pc[j] != 0; j++)
			len += snprintf(line + len, sizeof(line) - len, "%s0x%x", j == 0 ? " " : " < ",
			                (lock_sites[best].pc[j] & ~1u) - core_base);
		lock_sites[best].count = 0;
	}
	if (lock_elsewhere_us != 0)
		snprintf(line + len, sizeof(line) - len, "; %u ms elsewhere", lock_elsewhere_us / 1000);
	log_printf("%s", line);

	memset(lock_sites, 0, sizeof(lock_sites));
	lock_elsewhere_us = 0;
	lock_longest_us = 0;
	lock_count = 0;
	lock_total_us = 0;
}

/* ---- once per frame ---- */

static uint32_t percent(uint32_t part, uint32_t total) {
	return (part * 100 + (total >> 1)) / total;
}

/* A frame took more than 100 ms: [slow] names what the game thread was
 * doing, scaling the phase samples of the frame to its length. */
static void slow_report(uint32_t dt, const uint32_t win[PH_COUNT]) {
	char line[0x200];
	uint32_t sum = 0;

	for (int i = 0; i < PH_COUNT; i++)
		sum += win[i];
	if (sum == 0)
		sum = 1;
	int len = snprintf(line, sizeof(line), "[slow] frame %u: %u ms:", frame_count, dt / 1000);
	for (int i = 0; i < PH_COUNT; i++) {
		if (win[i] != 0)
			len += snprintf(line + len, sizeof(line) - len, " %s %u,", phase_names[i],
			                (uint32_t)((uint64_t)win[i] * dt / sum / 1000));
	}
	if (gl_run_max > 4)
		len += snprintf(line + len, sizeof(line) - len, " longest in one GL call %s about %u ms,",
		                gl_fn_name(gl_run_fn), (uint32_t)((uint64_t)gl_run_max * dt / sum / 1000));
	if (len > 0 && line[len - 1] == ',')
		line[len - 1] = '\0';
	log_printf("%s", line);
}

void prof_frame(void) {
	uint64_t now = plat_time_us();
	uint32_t now_lo = (uint32_t)now;

	if (game_thread == 0) {
		game_thread = plat_thread_id();
		__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(game_tp));
		for (int i = 0; i < PH_COUNT; i++)
			phase_snapshot[i] = phase_total[i];
		window_start = now;
		profile_minutes = cfg_get_int("ProfileMinutes", 0);
	}

	uint32_t win[PH_COUNT];
	for (int i = 0; i < PH_COUNT; i++) {
		win[i] = phase_window[i];
		phase_window[i] = 0;
	}

	/* Frame time buckets, and the frames that took more than 100 ms. */
	if (prev_frame_time != 0) {
		uint32_t dt = now_lo - (uint32_t)prev_frame_time;

		if (window_frames < sizeof(frame_us)/sizeof(frame_us[0]))
			frame_us[window_frames] = dt;
		window_frames++;
		if (dt < 35001) {
			buckets[0]++;
		} else if (dt < 42001) {
			buckets[1]++;
		} else if (dt < 50001) {
			buckets[2]++;
		} else if (dt < 67001) {
			buckets[3]++;
		} else {
			if (dt > 100000) {
				if (window_slowest_us < dt)
					window_slowest_us = dt;
				buckets[5]++;
				if (frame_count > 300) {
					/* not more than 20 lines in 10 seconds */
					int report = 1;
					if (now - slow_last < 10000001) {
						if (slow_budget < 1)
							report = 0;
						else
							slow_budget--;
					} else {
						slow_budget = 19;
						slow_last = now;
					}
					if (report)
						slow_report(dt, win);
				}
				goto frame_done;
			}
			buckets[4]++;
		}
		if (window_slowest_us < dt)
			window_slowest_us = dt;
	}
frame_done:
	gl_run_max = 0;
	prev_frame_time = now;

	/* What the game reads input for decides which profile a frame is filed
	 * under: 1 is exploring, 4 and 5 are fighting (kind 0), the rest menus. */
	int kind = gp_input_kind();
	if (kind != 1)
		kind = ((unsigned)(kind - 4) > 1) ? 2 : 0;
	frame_count++;
	dc_frame();
	input_kind = kind;
	frames_by_kind[kind]++;

	/* The function profiler starts once the game is past the loading. */
	if (pf_state == 0 && profile_minutes > 0 && kind != 2 && frame_count > 300)
		prof_start_pf();

	if (now - window_start < 10000000)
		return;

	/* ---- every 10 seconds ---- */
	uint32_t delta[PH_COUNT];
	uint32_t total = 0;
	for (int i = 0; i < PH_COUNT; i++) {
		delta[i] = phase_total[i] - phase_snapshot[i];
		phase_snapshot[i] = phase_total[i];
		total += delta[i];
	}
	uint64_t elapsed = now - window_start;
	uint32_t fps10 = (uint32_t)((uint64_t)window_frames * 10000000 / elapsed);
	uint32_t tenths = (uint32_t)(elapsed / 100000);
	uint32_t pct[6] = { 0, 0, 0, 0, 0, 0 };
	if (window_frames != 0) {
		for (int i = 0; i < 6; i++)
			pct[i] = percent(buckets[i], window_frames);
	}
	log_printf("[prof] %u.%u s: %u frames, %u.%u fps | frame times: 30 fps %u%%, 24 to 30 %u%%, 20 to 24 %u%%, 15 to 20 %u%%, 10 to 15 %u%%, under 10 %u%%, slowest %u ms",
	           (uint32_t)(elapsed / 1000000), tenths % 10, window_frames, fps10 / 10, fps10 % 10,
	           pct[0], pct[1], pct[2], pct[3], pct[4], pct[5], window_slowest_us / 1000);
	if (window_frames && window_frames <= sizeof(frame_us)/sizeof(frame_us[0])) {
		qsort(frame_us, window_frames, sizeof(frame_us[0]), compare_us);
		log_printf("[prof] frame time us: p50 %u, p95 %u, p99 %u | over 50 ms %u, over 100 ms %u",
		           frame_us[(window_frames * 50 - 1)/100], frame_us[(window_frames * 95 - 1)/100],
		           frame_us[(window_frames * 99 - 1)/100], buckets[3]+buckets[4]+buckets[5], buckets[5]);
	}

	uint32_t grass_gl = grass_samples - grass_prev;
	grass_prev = grass_samples;
	uint32_t particles_gl = particles_samples - particles_prev;
	particles_prev = particles_samples;
	/* The grass includes its wind; the particles are listed on their own
	 * (they are updated and drawn during the world render). */
	if (total == 0)
		total = 1;
	log_printf("[prof] game thread (%u samples): game logic %u%%, world render %u%% (shadows %u%%, grass %u%%, of it wind %u%%), particles %u%%, GUI %u%%, sound %u%%, other game code %u%% | GL calls %u%% (for grass %u%%, for particles %u%%), waiting for the GL thread %u%%, shader compiles %u%% | swap, mostly waiting for the GPU %u%% | game-thread sleeping %u%%, waiting for the screen %u%% | file reads %u%%",
	           total == 1 ? 0u : total, percent(delta[PH_LOGIC], total),
	           percent(delta[PH_RENDER] + delta[PH_SHADOW] + delta[PH_GRASS] + delta[PH_WIND], total),
	           percent(delta[PH_SHADOW], total), percent(delta[PH_GRASS] + delta[PH_WIND], total),
	           percent(delta[PH_WIND], total), percent(delta[PH_PARTICLES], total),
	           percent(delta[PH_GUI], total), percent(delta[PH_SOUND], total),
	           percent(delta[PH_OTHER], total), percent(delta[PH_GL], total),
	           percent(grass_gl, total), percent(particles_gl, total), percent(delta[PH_GLWAIT], total),
	           percent(delta[PH_SHADER], total),
	           percent(delta[PH_SWAP], total), percent(delta[PH_SLEEP], total),
	           percent(delta[PH_PACE], total), percent(delta[PH_FILE], total));
	pacing_report();

	/* the parts (inclusive) */
	{
		char line[600];
		int len = snprintf(line, sizeof(line), "[prof] parts of the game thread (inclusive):");
		for (int i = 0; i < PART_COUNT && len < (int)sizeof(line); i++) {
			uint32_t d = part_hist[i] - part_prev[i];
			part_prev[i] = part_hist[i];
			len += snprintf(line + len, sizeof(line) - len, "%s %s %u%%", i ? "," : "", part_names[i],
			                percent(d, total));
		}
		log_printf("%s", line);
	}

	/* Heap and log. */
	uint32_t write_us, sync_us;
	uint32_t allocs = g_heap_allocs, frees = g_heap_frees;
	uint32_t frames = window_frames ? window_frames : 1;
	log_take_slowest(&write_us, &sync_us);
	uint32_t hc_hits, hc_kept;
	heap_cache_stats(&hc_hits, &hc_kept);
	static uint32_t hc_hits_prev, hc_kept_prev;
	log_printf("[prof] heap calls per frame: %u allocations, %u frees; the game thread's block cache gave %u and kept %u | log: slowest card write %u ms, slowest sync %u ms",
	           (allocs - heap_allocs_prev) / frames, (frees - heap_frees_prev) / frames,
	           (hc_hits - hc_hits_prev) / frames, (hc_kept - hc_kept_prev) / frames, write_us / 1000, sync_us / 1000);
	hc_hits_prev = hc_hits;
	hc_kept_prev = hc_kept;
	heap_allocs_prev = allocs;
	heap_frees_prev = frees;

	/* The sound helper of the game patches. */
	uint32_t snd[SOUND_COUNTERS];
	gp_counters(snd);
	uint32_t gone = fs_gone_hits();
	uint32_t render_lines = gp_skin_calls();
	log_printf("[prof] sound helper: listener %u values in %u passes | volumes %u queued (%u replaced while queued), %u set at once as their sound started, %u set early, %u dropped | %u streams closed (%u of them stopped, the rest finished) | %u master reverbs | the game thread waited for it %u times (%u ms) | stream/sample retries %u (%u recovered, peak %u pending closes) | %u opens of missing files skipped | %u render log lines",
	           snd[0] - sound_prev[0], snd[1] - sound_prev[1], snd[2] - sound_prev[2],
	           snd[3] - sound_prev[3], snd[4] - sound_prev[4], snd[5] - sound_prev[5],
	           snd[6] - sound_prev[6], snd[7] - sound_prev[7], snd[GP_STOPS_CLOSED] - sound_prev[GP_STOPS_CLOSED],
	           snd[GP_REVERBS_QUEUED] - sound_prev[GP_REVERBS_QUEUED], snd[8] - sound_prev[8],
	           (snd[9] - sound_prev[9]) / 1000, snd[10] - sound_prev[10],
	           snd[GP_RETRY_SUCCESS] - sound_prev[GP_RETRY_SUCCESS], snd[GP_CLOSE_PEAK],
	           gone - fs_gone_prev, render_lines - render_log_prev);
	memcpy(sound_prev, snd, sizeof(snd));
	render_log_prev = render_lines;
	fs_gone_prev = gone;

	/* Texture conversion. */
	uint32_t ta, tb, tc, td, te;
	gp_sound_counters(&ta, &tb, &tc, &td, &te);
	if (ta != tex_prev_a || tc != tex_prev_c || td != tex_prev_d || te != tex_prev_e)
		log_printf("[prof] textures: %u DXT levels sent as they are (%u KB), %u reserved at creation, %u levels and %u surfaces left to the game",
		           ta - tex_prev_a, tb - tex_prev_b, tc - tex_prev_c, td - tex_prev_d, te - tex_prev_e);
	tex_prev_a = ta;
	tex_prev_b = tb;
	tex_prev_c = tc;
	tex_prev_d = td;
	tex_prev_e = te;

	gl_time_report();
	gt_time_report();
	dc_report();
	d3dq_report();
	if (lock_count != 0)
		lock_report();

	window_start = now;
	window_frames = 0;
	memset(buckets, 0, sizeof(buckets));
	window_slowest_us = 0;
}
