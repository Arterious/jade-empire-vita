#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include "clocks.h"
#include "gamepatch.h"
#include "heap.h"
#include "d3dq.h"
#include "directcall.h"
#include "log.h"
#include "plat.h"
#include "watchdog.h"
#include "glthread.h"

#define MAX_THREADS      128
#define CPU_REPORT_US    10000000   /* [cpu] every 10 seconds */
#define CPU_LINE_SIZE    600
#define CPU_LINE_LIMIT   0x227      /* stop adding threads when the line is nearly full */

/* Affinity for new threads once the game thread has a core of its own. */
#define GAME_CORE_MASK   0x10000    /* core 0 */
#define OTHER_CORES_MASK 0x60000    /* cores 1 and 2 */

typedef struct {
	SceUID thid;
	char name[32];
	uint64_t last_run;      /* run clocks at the previous [wd] dump */
} thread_slot_t;

static volatile int thread_count;   /* may run past MAX_THREADS: slots are claimed atomically */
static thread_slot_t threads[MAX_THREADS];
static int new_thread_affinity;     /* 0 until threads_pin_game */

/* State of cpu_report: the run clocks seen at the last report, per slot. */
static uint64_t cpu_last_us;
static char cpu_seen[MAX_THREADS];
static uint64_t cpu_prev_run[MAX_THREADS];

static int slot_count(void) {
	return thread_count < MAX_THREADS ? thread_count : MAX_THREADS;
}

/* [cpu]: how much of one core each thread used in the last 10 seconds,
 * busiest first. Called once a second by the watchdog. */
void cpu_report(void) {
	uint64_t now = plat_time_us();
	if (cpu_last_us != 0 && now - cpu_last_us < CPU_REPORT_US)
		return;
	uint64_t was = cpu_last_us;
	cpu_last_us = now;

	int n = slot_count();
	struct { int slot; uint32_t delta; } used[MAX_THREADS];
	unsigned nused = 0;

	for (int i = 0; i < n; i++) {
		SceKernelThreadInfo info;
		memset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		if (sceKernelGetThreadInfo(threads[i].thid, &info) < 0)
			continue;
		if (cpu_seen[i] && was != 0) {
			uint32_t delta = (uint32_t)info.runClocks - (uint32_t)cpu_prev_run[i];
			if (delta != 0) {
				used[nused].slot = i;
				used[nused].delta = delta;
				nused++;
			}
		}
		cpu_seen[i] = 1;
		cpu_prev_run[i] = info.runClocks;
	}
	if (nused == 0 || was == 0)
		return;

	/* insertion sort, largest first */
	for (unsigned i = 1; i < nused; i++) {
		for (unsigned j = i; j > 0 && used[j - 1].delta < used[j].delta; j--) {
			typeof(used[0]) tmp = used[j - 1];
			used[j - 1] = used[j];
			used[j] = tmp;
		}
	}

	uint32_t elapsed = (uint32_t)now - (uint32_t)was;
	int cpu_mhz = scePowerGetArmClockFrequency();
	unsigned timed = clocks_last_mhz();
	int gpu_mhz = scePowerGetGpuClockFrequency();

	char line[CPU_LINE_SIZE];
	int len = snprintf(line, sizeof(line),
	                   "[cpu] last %u s (CPU %d MHz by the system, about %u MHz timed; GPU %d MHz by the system), share of one core:",
	                   (elapsed + 500000u) / 1000000u, cpu_mhz, timed, gpu_mhz);
	unsigned pct = (unsigned)((uint64_t)used[0].delta * 100 / elapsed);
	const char *sep = "";
	for (unsigned i = 0; pct != 0; ) {
		len += snprintf(line + len, sizeof(line) - len, "%s %s %u%%", sep,
		                threads[used[i].slot].name, pct);
		i++;
		if (len > CPU_LINE_LIMIT || (int)nused <= (int)i)
			break;
		pct = (unsigned)((uint64_t)used[i].delta * 100 / elapsed);
		sep = ",";
	}
	log_printf("%s", line);
}

void cpu_add_thread(SceUID thid, const char *name) {
	int idx = __atomic_fetch_add(&thread_count, 1, __ATOMIC_SEQ_CST);
	if (idx >= MAX_THREADS)
		return;
	threads[idx].thid = thid;
	threads[idx].last_run = 0;
	snprintf(threads[idx].name, sizeof(threads[idx].name), "%s", name ? name : "?");
}

/* Registers a thread that already exists (nothing calls this in v0.1.20;
 * it is the 14 byte function at 0x81021a2c). */
void wd_register_thread(SceUID thid, const char *name) {
	if (thid >= 0)
		cpu_add_thread(thid, name);
}

/* What a thread waits for, from SceKernelThreadInfo.waitType. */
static const char *wait_type_name(uint32_t type) {
	switch (type) {
	case 0x1:      return "delay";
	case 0x2:      return "thread end";
	case 0x4:      return "signal";
	case 0x10:     return "event flag";
	case 0x20:     return "sema";
	case 0x40:     return "mutex";
	case 0x80:     return "rwlock";
	case 0x100:
	case 0x200:    return "cond";
	case 0x1000:
	case 0x2000:   return "fast mutex";
	case 0x10000:
	case 0x20000:  return "event";
	case 0x40000:  return "msg pipe";
	case 0x80000:  return "lw mutex";
	case 0x100000:
	case 0x200000: return "lw cond";
	default:       return "?";
	}
}

static const char *status_name(uint32_t status) {
	switch (status) {
	case 0x1:   return "RUNNING";
	case 0x2:   return "ready";
	case 0x4:   return "standby";
	case 0x8:   return "waiting";
	case 0x10:  return "dormant";
	case 0x20:  return "deleted";
	case 0x40:  return "dead";
	case 0x80:  return "stagnant";
	case 0x100: return "suspended";
	default:    return "?";
	}
}

static void describe_wait(char *out, int size, const SceKernelThreadInfo *info) {
	if (info->waitId > 0) {
		SceKernelSemaInfo sema;
		memset(&sema, 0, sizeof(sema));
		sema.size = sizeof(sema);
		if (sceKernelGetSemaInfo(info->waitId, &sema) >= 0) {
			snprintf(out, size, "on sema '%s' (count %d/%d, %d waiting)", sema.name,
			         sema.currentCount, sema.maxCount, sema.numWaitThreads);
			return;
		}
		SceKernelMutexInfo mutex;
		memset(&mutex, 0, sizeof(mutex));
		mutex.size = sizeof(mutex);
		if (sceKernelGetMutexInfo(info->waitId, &mutex) >= 0) {
			snprintf(out, size, "on mutex '%s' (held %d by 0x%x, %d waiting)", mutex.name,
			         mutex.currentCount, mutex.currentOwnerId, mutex.numWaitThreads);
			return;
		}
		SceKernelEventFlagInfo evf;
		memset(&evf, 0, sizeof(evf));
		evf.size = sizeof(evf);
		if (sceKernelGetEventFlagInfo(info->waitId, &evf) >= 0) {
			snprintf(out, size, "on event flag '%s' (bits 0x%x)", evf.name, evf.currentPattern);
			return;
		}
	}
	snprintf(out, size, "on %s (type 0x%x id 0x%x)", wait_type_name(info->waitType), info->waitType,
	         info->waitId);
}

/* No file call and no new stage for `secs` seconds: say where everything is. */
static void wd_check(unsigned secs) {
	log_printf("[wd] ---- no progress for %u s; stage: %s; last file: %s", secs, log_stage_name(),
	           log_last_file());
	plat_mem_report("wd");
	gt_hang_note(secs);
	if (secs >= 10) {
		dc_crash_note();
	}

	int n = slot_count();
	for (int i = 0; i < n; i++) {
		SceKernelThreadInfo info;
		memset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		if (sceKernelGetThreadInfo(threads[i].thid, &info) < 0)
			continue;
		/* threads that are over (dormant, deleted, dead) are not interesting */
		if (info.status == 0x10 || info.status == 0x30 || info.status == 0x40)
			continue;

		uint64_t run_clocks = info.runClocks;
		uint32_t run_ms = (uint32_t)(run_clocks / 1000);
		uint32_t delta_ms = (uint32_t)((run_clocks - threads[i].last_run) / 1000);
		threads[i].last_run = run_clocks;

		char wait[128];
		memset(wait, 0, sizeof(wait));
		if (info.status == 0x8)
			describe_wait(wait, sizeof(wait), &info);

		log_printf("[wd]   0x%08x %-28s %-8s prio %3d cpu %d  run %u ms (+%u) %s", threads[i].thid,
		           threads[i].name, status_name(info.status), info.currentPriority,
		           info.currentCpuId, run_ms, delta_ms, wait);
	}
	log_flush();
}

/* je_watchdog. Progress means a file call or a new start-up stage. The dump
 * comes after 5 s without progress, then 10, 20, 40, 120, 200 ... seconds. */
static void wd_thread(void *arg) {
	uint64_t since = plat_time_us();
	unsigned limit = 5;
	uint32_t last_io = 0xffffffffu;
	int last_stage = -1;

	for (;;) {
		plat_sleep_us(1000000);
		io_report();
		clocks_watch();
		gp_speed_report();
		cpu_report();
		heap_report("heap moved", 0);

		int stage = log_stage_count();
		uint32_t io = g_io_activity;
		uint64_t now = plat_time_us();
		if (io != last_io || stage != last_stage) {
			limit = 5;
			last_io = io;
			last_stage = stage;
			since = now;
			continue;
		}
		unsigned secs = (unsigned)((now - since) / 1000000);
		if (limit <= secs) {
			wd_check(secs);
			if (limit < 0x28)
				limit <<= 1;
			else
				limit += 0x50;
		}
	}
}

/* Starts the watchdog; the calling thread (main) is registered as "loader". */
void wd_start(void) {
	SceUID me = sceKernelGetThreadId();
	if (me >= 0)
		cpu_add_thread(me, "loader");
	plat_thread_start("je_watchdog", wd_thread, NULL, 0x8000, 0);
}

/* A thread that was started some other way (pthread-embedded's, SDL's) gets
 * its name when it knows it; the newest slot with this id wins. */
void wd_name_thread(SceUID thid, const char *name) {
	for (int i = slot_count() - 1; i >= 0; i--) {
		if (threads[i].thid == thid) {
			snprintf(threads[i].name, sizeof(threads[i].name), "%s", name ? name : "?");
			return;
		}
	}
}

/* PinThreads: the game thread gets core 0 to itself; every other thread
 * moves to cores 1 and 2, and so do the threads started from now on. */
void threads_pin_game(SceUID game_thid) {
	if (sceKernelChangeThreadCpuAffinityMask(game_thid, GAME_CORE_MASK) < 0) {
		log_printf("[thread] the game thread could not be given a core of its own (0x%08x): threads stay where the system puts them",
		           game_thid);
		return;
	}
	new_thread_affinity = OTHER_CORES_MASK;

	int moved = 0, refused = 0;
	int n = slot_count();
	for (int i = 0; i < n; i++) {
		if (threads[i].thid == game_thid)
			continue;
		if (sceKernelChangeThreadCpuAffinityMask(threads[i].thid, OTHER_CORES_MASK) < 0)
			refused++;
		else
			moved++;
	}
	log_printf("[thread] the game thread runs alone on core 0; %d other threads moved to cores 1 and 2 (%d refused), new threads start there",
	           moved, refused);
}

SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int prio, int stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam *opt);
SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int prio, int stack,
                                    SceUInt attr, int affinity, const SceKernelThreadOptParam *opt)
	__attribute__((alias("wd_create_thread")));

static const char *next_name;   /* wd_name_next_thread */
static int next_prio;
static SceUID next_owner;

void wd_name_next_thread(const char *name, int prio) {
	next_owner = name ? sceKernelGetThreadId() : 0;
	next_prio = prio;
	next_name = name;
}

SceUID wd_create_thread(const char *name, SceKernelThreadEntry entry, int prio, int stack,
                        SceUInt attr, int affinity, const SceKernelThreadOptParam *opt) {
	SceUID thid = -1;
	if (next_name != NULL && sceKernelGetThreadId() == next_owner) {
		name = next_name;
		prio = next_prio;
		next_name = NULL;
	}
	if (affinity == 0 && new_thread_affinity != 0) {
		affinity = new_thread_affinity;
		thid = __real_sceKernelCreateThread(name, entry, prio, stack, attr, affinity, opt);
		if (thid < 0)   /* the pinned affinity was refused: try the way the caller asked */
			affinity = 0;
	}
	if (thid < 0)
		thid = __real_sceKernelCreateThread(name, entry, prio, stack, attr, affinity, opt);
	if (thid >= 0)
		cpu_add_thread(thid, name);
	log_printf("[thread] '%s' prio 0x%x stack %u KB affinity 0x%x -> 0x%x", name ? name : "?", prio,
	           (unsigned)stack >> 10, affinity, thid);
	return thid;
}
