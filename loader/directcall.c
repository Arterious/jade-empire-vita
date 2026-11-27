#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <elf.h>

#include "config.h"
#include "directcall.h"
#include "log.h"
#include "plat.h"
#include "usercfg.h"

#ifndef R_ARM_JUMP_SLOT
#define R_ARM_JUMP_SLOT 22
#endif

#define DC_TRIAL_PATH   DATA_PATH "/directcalls_trial"
#define DC_TRIAL_FRAMES 3600
#define DC_QUEUE        16384
#define DC_REPEATS      2000          /* calls a second from refused sites that give a slot back */

enum { DC_OFF = 0, DC_LEARNING = 1, DC_GIVEN_BACK = 2, DC_HOOKED = 3 };

extern void dc_trampoline(void);
uint32_t dc_learn(uint32_t slot, uint32_t lr);

static int dc_on;
static so_module_t *dc_mod;
static uint32_t dc_text_lo, dc_text_hi;
static uint32_t dc_got_lo, dc_nslots;          /* slot index = (address - dc_got_lo) / 4 */
static uint32_t *dc_target;                    /* the slot's own target (0: not one of ours) */
static uint32_t *dc_stub;                      /* its PLT stub */
static volatile uint8_t *dc_state;
static volatile uint16_t *dc_fails;
static volatile uint32_t *dc_repeat;           /* calls from sites looked at before, this second */
static uint32_t *dc_seen;                      /* one bit per halfword of code: site looked at */
static uint32_t *dc_bad;                       /* ... and refused */

typedef struct {
	uint32_t site;
	uint32_t next;                             /* index in dc_sites, 0 ends the list */
} dc_site_t;
static dc_site_t *dc_sites;
static uint32_t dc_sites_max, dc_sites_used = 1;
static uint32_t *dc_head;                      /* per slot: its sites made direct */

typedef struct {
	uint32_t site, insn, slot;
} dc_job_t;
static dc_job_t dc_q[DC_QUEUE];
static uint32_t dc_q_head, dc_q_count;
static plat_mutex_t dc_lock;                   /* the queue, the site lists, code writes */
static plat_signal_t dc_wake;

static volatile uint32_t dc_calls;             /* calls through the trampoline */
static volatile uint32_t dc_refused;           /* sites that are not a BLX/BL to their stub */
static volatile uint32_t dc_queue_full;
static uint32_t dc_made;                       /* sites made direct (patch thread) */
static uint32_t dc_learning_slots, dc_given_back, dc_hooked_late;
static uint32_t dc_calls_prev, dc_made_prev, dc_refused_prev;
static int dc_trial;
static uint32_t dc_frames;

#include "dc_insn.h"

/* ---- the trampoline's side ---- */

static void dc_refuse(uint32_t idx) {
	__atomic_add_fetch(&dc_refused, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&dc_fails[idx], 1, __ATOMIC_RELAXED);
}

uint32_t dc_learn(uint32_t slot, uint32_t lr) {
	uint32_t idx = (slot - dc_got_lo) >> 2;
	uint32_t target = dc_target[idx];
	__atomic_add_fetch(&dc_calls, 1, __ATOMIC_RELAXED);
	if (dc_state[idx] != DC_LEARNING)
		return target;

	int thumb = lr & 1;
	uint32_t site = (lr & ~1u) - 4;
	if (site < dc_text_lo || site + 4 > dc_text_hi || (!thumb && (site & 3))) {
		dc_refuse(idx);
		return target;
	}
	uint32_t bit = (site - dc_text_lo) >> 1;
	uint32_t mask = 1u << (bit & 31);
	if (__atomic_fetch_or(&dc_seen[bit >> 5], mask, __ATOMIC_RELAXED) & mask) {

		if (__atomic_load_n(&dc_bad[bit >> 5], __ATOMIC_RELAXED) & mask)
			dc_repeat[idx]++;
		return target;
	}

	uint32_t insn;
	if ((site & 3) != 0) {
		__atomic_fetch_or(&dc_bad[bit >> 5], mask, __ATOMIC_RELAXED);
		dc_refuse(idx);          /* A live Thumb call spanning two words cannot be replaced atomically. */
		return target;
	}
	if (thumb) {
		uint32_t hw1 = *(const uint16_t *)site, hw2 = *(const uint16_t *)(site + 2);
		if ((hw1 & 0xf800) != 0xf000 || (hw2 & 0xd001) != 0xc000 ||
		    ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(hw1, hw2) != dc_stub[idx] ||
		    !thumb_call_encode(site, target, &insn)) {
			__atomic_fetch_or(&dc_bad[bit >> 5], mask, __ATOMIC_RELAXED);
			dc_refuse(idx);
			return target;
		}
	} else {
		uint32_t w = *(const uint32_t *)site;
		if ((w & 0x0f000000) != 0x0b000000 || (w >> 28) == 0xf ||
		    site + 8 + (uint32_t)(((int32_t)(w << 8) >> 8) << 2) != dc_stub[idx] ||
		    !arm_call_encode(site, w, target, &insn)) {
			__atomic_fetch_or(&dc_bad[bit >> 5], mask, __ATOMIC_RELAXED);
			dc_refuse(idx);
			return target;
		}
	}

	plat_mutex_lock(&dc_lock);
	if (dc_q_count < DC_QUEUE) {
		dc_job_t *j = &dc_q[(dc_q_head + dc_q_count) % DC_QUEUE];
		j->site = site | (uint32_t)thumb;      /* bit 0: a Thumb site */
		j->insn = insn;
		j->slot = idx;
		dc_q_count++;
		plat_mutex_unlock(&dc_lock);
		plat_signal_raise(&dc_wake);
	} else {
		plat_mutex_unlock(&dc_lock);
		/* look at it again later */
		__atomic_fetch_and(&dc_seen[bit >> 5], ~mask, __ATOMIC_RELAXED);
		__atomic_add_fetch(&dc_queue_full, 1, __ATOMIC_RELAXED);
	}
	return target;
}

/* ---- the patch thread ---- */

static void dc_write(uint32_t site, uint32_t insn) {
	plat_text_write((void *)site, &insn, 4);
	plat_flush_caches((void *)site, 4);
}

static void dc_check_repeats(void) {
	for (uint32_t idx = 0; idx < dc_nslots; idx++) {
		uint32_t r = dc_repeat[idx];
		if (r == 0)
			continue;
		dc_repeat[idx] = 0;
		if (r > DC_REPEATS && dc_state[idx] == DC_LEARNING) {
			plat_mutex_lock(&dc_lock);
			if (dc_state[idx] == DC_LEARNING) {
				dc_state[idx] = DC_GIVEN_BACK;
				*(volatile uint32_t *)(dc_got_lo + idx * 4) = dc_target[idx];
				dc_given_back++;
			}
			plat_mutex_unlock(&dc_lock);
		}
	}
}

static void dc_patch_thread(void *arg) {
	(void)arg;
	uint64_t next_check = plat_time_us() + 1000000;
	for (;;) {
		plat_signal_wait(&dc_wake, 100000);
		uint64_t now = plat_time_us();
		if (now >= next_check) {
			dc_check_repeats();
			next_check = now + 1000000;
		}
		for (;;) {
			plat_mutex_lock(&dc_lock);
			if (dc_q_count == 0) {
				plat_mutex_unlock(&dc_lock);
				break;
			}
			dc_job_t j = dc_q[dc_q_head];
			dc_q_head = (dc_q_head + 1) % DC_QUEUE;
			dc_q_count--;
			if (dc_state[j.slot] == DC_LEARNING && dc_sites_used < dc_sites_max) {
				dc_write(j.site & ~1u, j.insn);
				dc_sites[dc_sites_used].site = j.site;
				dc_sites[dc_sites_used].next = dc_head[j.slot];
				dc_head[j.slot] = dc_sites_used++;
				dc_made++;
			}
			plat_mutex_unlock(&dc_lock);
		}
	}
}

/* ---- set up ---- */

static int dc_target_ok(uint32_t v) {
	v &= ~1u;
	for (so_module_t *m = so_first(); m; m = m->next) {
		if (v >= m->text_base && v < m->text_base + m->text_size)
			return 1;
	}
	return 0;
}

static void dc_trial_check(void) {
	if (plat_trial_found(DC_TRIAL_PATH)) {
		dc_trial = -1;
		return;
	}
	plat_trial_begin(DC_TRIAL_PATH);
	dc_trial = 1;
}

static so_module_t *dc_after_profile;           /* set up once the profile is done */

static void dc_setup(so_module_t *core);

void dc_init(so_module_t *core) {
	if (cfg_get_int("DirectCalls", 0) == 0) {
		log_printf("[directcalls] off (DirectCalls=0)");
		return;
	}
	if (cfg_get_int("ProfileMinutes", 0) > 0) {
		dc_after_profile = core;
		log_printf("[directcalls] waiting for the profile (ProfileMinutes): the function profiler needs every call "
		           "to go through its slot; they start once it is done");
		return;
	}
	dc_setup(core);
}

void dc_profile_done(void) {
	so_module_t *core = dc_after_profile;
	dc_after_profile = NULL;
	if (core) {
		log_printf("[directcalls] the profile is done: starting");
		dc_setup(core);
	}
}

static void dc_setup(so_module_t *core) {
	dc_trial_check();
	if (dc_trial < 0) {
		log_printf("[directcalls] off for this start: the last start that had them stopped, crashed or hung in its "
		           "first %u frames (%s); the next start tries again", DC_TRIAL_FRAMES, DC_TRIAL_PATH);
		return;
	}
	uint64_t t0 = plat_time_us();
	dc_mod = core;
	dc_text_lo = core->text_base;
	dc_text_hi = core->text_base + core->text_size;

	/* the JUMP_SLOT range */
	const Elf32_Rel *rel = (const Elf32_Rel *)core->plt_rel;
	uint32_t lo = 0xffffffff, hi = 0;
	for (int i = 0; i < core->num_plt_rel; i++) {
		if (ELF32_R_TYPE(rel[i].r_info) != R_ARM_JUMP_SLOT)
			continue;
		uint32_t a = core->base + rel[i].r_offset;
		if (a < lo)
			lo = a;
		if (a > hi)
			hi = a;
	}
	if (hi < lo) {
		log_printf("[directcalls] off: the library has no PLT slots");
		return;
	}
	dc_got_lo = lo;
	dc_nslots = (hi - lo) / 4 + 1;
	uint32_t code_halfwords = (dc_text_hi - dc_text_lo) / 2;
	dc_target = calloc(dc_nslots, 4);
	dc_stub = calloc(dc_nslots, 4);
	dc_state = calloc(dc_nslots, 1);
	dc_fails = calloc(dc_nslots, 2);
	dc_repeat = calloc(dc_nslots, 4);
	dc_head = calloc(dc_nslots, 4);
	dc_seen = calloc((code_halfwords + 31) / 32, 4);
	dc_bad = calloc((code_halfwords + 31) / 32, 4);
	dc_sites_max = 262144;
	dc_sites = malloc(dc_sites_max * sizeof(dc_site_t));
	if (!dc_target || !dc_stub || !dc_state || !dc_fails || !dc_repeat || !dc_head || !dc_seen || !dc_bad || !dc_sites ||
	    plat_mutex_init(&dc_lock, "je_dc") != 0 || plat_signal_init(&dc_wake, "je_dcwake") != 0) {
		log_printf("[directcalls] off: no memory for the tables");
		return;
	}

	/* the stubs: runs of 12-byte entries naming JUMP_SLOTs */
	uint32_t stubs = 0;
	for (uint32_t p = dc_text_lo; p + 12 <= dc_text_hi; p += 4) {
		uint32_t s = plt_stub_slot(p);
		if (s < lo || s > hi || ((s - lo) & 3))
			continue;
		uint32_t next = p + 24 <= dc_text_hi ? plt_stub_slot(p + 12) : 0;
		uint32_t prev = p >= dc_text_lo + 12 ? plt_stub_slot(p - 12) : 0;
		if ((next < lo || next > hi) && (prev < lo || prev > hi))
			continue;
		dc_stub[(s - lo) / 4] = p;
		stubs++;
		p += 8;
	}

	/* the slots of the library's own functions start learning */
	uint32_t own = 0, elsewhere = 0, nostub = 0;
	for (int i = 0; i < core->num_plt_rel; i++) {
		if (ELF32_R_TYPE(rel[i].r_info) != R_ARM_JUMP_SLOT)
			continue;
		uint32_t a = core->base + rel[i].r_offset;
		uint32_t idx = (a - lo) / 4;
		uint32_t v = *(volatile uint32_t *)a;
		dc_target[idx] = v;
		if (!dc_target_ok(v)) {
			elsewhere++;
			continue;
		}
		if (dc_stub[idx] == 0) {
			nostub++;
			continue;
		}
		own++;
	}
	if (plat_thread_start("je_dcpatch", dc_patch_thread, NULL, 0x4000, 1) != 0) {
		log_printf("[directcalls] off: the patch thread could not start");
		return;
	}
	for (uint32_t idx = 0; idx < dc_nslots; idx++) {
		uint32_t v = dc_target[idx];
		if (v == 0 || dc_stub[idx] == 0 || !dc_target_ok(v))
			continue;
		dc_state[idx] = DC_LEARNING;
		*(volatile uint32_t *)(lo + idx * 4) = (uint32_t)(uintptr_t)dc_trampoline;
	}
	dc_learning_slots = own;
	dc_on = 1;
	log_printf("[directcalls] on: %u PLT slots of functions in the game's libraries learn their callers (%u stubs "
	           "found; %u slots lead to the loader, %u without a stub), %u ms", own, stubs, elsewhere, nostub,
	           (unsigned)((plat_time_us() - t0) / 1000));
}

void dc_slot_hooked(uintptr_t slot) {
	if (!dc_on || slot < dc_got_lo || slot >= dc_got_lo + dc_nslots * 4)
		return;
	uint32_t idx = (slot - dc_got_lo) / 4;
	plat_mutex_lock(&dc_lock);
	if (dc_state[idx] != DC_LEARNING && dc_head[idx] == 0) {
		plat_mutex_unlock(&dc_lock);
		return;
	}
	dc_state[idx] = DC_HOOKED;
	uint32_t n = 0;
	for (uint32_t s = dc_head[idx]; s != 0; s = dc_sites[s].next) {
		uint32_t site = dc_sites[s].site;
		uint32_t insn;
		if (original_call(site & ~1u, dc_stub[idx], site & 1, &insn)) {
			dc_write(site & ~1u, insn);
			n++;
		}
	}
	dc_head[idx] = 0;
	dc_hooked_late++;
	plat_mutex_unlock(&dc_lock);
	log_printf("[directcalls] a slot was hooked after its callers began to learn: %u call sites put back", n);
}

void dc_frame(void) {
	if (dc_trial > 0 && ++dc_frames == DC_TRIAL_FRAMES) {
		dc_trial = 0;
		plat_delete_file(DC_TRIAL_PATH);
		log_printf("[directcalls] %u frames with direct calls: the trial is over", DC_TRIAL_FRAMES);
	}
}

void dc_crash_note(void) {
	if (dc_on)
		plat_trial_begin(DC_TRIAL_PATH);
}

void dc_report(void) {
	if (!dc_on)
		return;
	uint32_t calls = dc_calls, made = dc_made, refused = dc_refused;
	log_printf("[directcalls] %u call sites made direct (+%u in the last 10 s, %u queued), %u refused (+%u), "
	           "%u calls through the trampoline in the last 10 s | slots: %u learning, %u given back, %u hooked "
	           "later, queue full %u times",
	           made, made - dc_made_prev, dc_q_count, refused, refused - dc_refused_prev, calls - dc_calls_prev,
	           dc_learning_slots - dc_given_back - dc_hooked_late, dc_given_back, dc_hooked_late, dc_queue_full);
	dc_calls_prev = calls;
	dc_made_prev = made;
	dc_refused_prev = refused;
}
