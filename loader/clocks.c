#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/vshbridge.h>

#include "clocks.h"
#include "config.h"
#include "log.h"
#include "plat.h"

#ifndef JE_TITLEID
#define JE_TITLEID "JADE00001"
#endif

/* ---- timing ---- */

#define MEASURE_PASSES 12500       /* 64 adds a pass: 800,000 cycles, 1.6 ms at 500 MHz */
#define MEASURE_CYCLES (64ull * MEASURE_PASSES)
#define MEASURE_CLEAN 3            /* runs that no other thread interrupted */
#define MEASURE_TRIES 16

static uint32_t __attribute__((noinline)) loop64_us(void) {
	uint32_t acc = 0;
	uint32_t t0 = (uint32_t)plat_time_us();
	for (int n = MEASURE_PASSES; n != 0; n--)
		__asm__ volatile(".rept 64\n\tadd %0, %0, #1\n\t.endr\n\t" : "+r"(acc));
	return (uint32_t)plat_time_us() - t0;
}

/* How often this thread has given way to another one (preempted, waited or
 * moved to another core). */
static uint32_t thread_switches(void) {
	SceKernelThreadInfo info;
	memset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0)
		return 0xffffffffu;
	return info.threadPreemptCount + info.threadReleaseCount + (uint32_t)info.changeCpuCount;
}

static unsigned measure_runs, measure_interrupted;

unsigned clock_measure_mhz(void) {
	uint32_t best = 0xffffffffu;
	int clean = 0;
	for (int i = 0; i < MEASURE_TRIES && clean < MEASURE_CLEAN; i++) {
		uint32_t s0 = thread_switches();
		uint32_t dt = loop64_us();
		uint32_t s1 = thread_switches();
		measure_runs++;
		if (s0 == 0xffffffffu || s1 != s0 || dt == 0) {
			measure_interrupted++;
			continue;
		}
		clean++;
		if (dt < best)
			best = dt;
	}
	if (clean == 0)
		return 0;
	return (unsigned)((MEASURE_CYCLES + best / 2) / best);
}

/* ---- PSVshellPlus ---- */

/* PSVSClockFrequency: CPU, GPU, crossbar, bus (in that order); room for more
 * in case a later version copies a larger one. */
typedef struct {
	int cpu, gpu, xbar, bus;
	int spare[12];
} psvs_clocks_t;

int psvsGetClockFrequency(psvs_clocks_t *clocks);   /* psvs_stub.S, weak */
int psvsSetArmClockFrequency(int clock);

/* A linked syscall import is "movw r12, #number; svc 0; bx lr". Unlinked, the
 * stub still holds its flags and NIDs, which are no code at all. */
static int psvs_stub_linked(const void *fn) {
	const uint32_t *w = (const uint32_t *)((uintptr_t)fn & ~(uintptr_t)1);
	return w[1] == 0xef000000u && w[2] == 0xe12fff1eu;
}

static int psvs_api;               /* PSVshellPlus_Kernel loaded and both imports linked */

/* ---- plugins and profiles ---- */

static int kernel_module_loaded(const char *name) {
	uint32_t buf[16];
	memset(buf, 0, sizeof(buf));
	return _vshKernelSearchModuleByName(name, buf) >= 0;
}

/* The modules in this process that are not the system's: user plugins
 * (oclockvita and the like) show up here. */
static void process_modules(char *out, int size) {
	SceUID ids[96];
	SceSize num = sizeof(ids) / sizeof(ids[0]);
	int len = 0;
	out[0] = '\0';
	if (sceKernelGetModuleList(0xff, ids, &num) < 0)
		return;
	for (SceSize i = 0; i < num && i < sizeof(ids) / sizeof(ids[0]); i++) {
		SceKernelModuleInfo info;
		memset(&info, 0, sizeof(info));
		info.size = sizeof(info);
		if (sceKernelGetModuleInfo(ids[i], &info) < 0)
			continue;
		if (strncmp(info.module_name, "Sce", 3) == 0)
			continue;
		len += snprintf(out + len, size - len, "%s%.28s", len ? ", " : "", info.module_name);
		if (len >= size - 1)
			break;
	}
}

#define PSVS_PROFILE_DIR "ur0:data/PSVshell/profiles/"

typedef struct {               /* PSVshellPlus: "PSVS0300" */
	char ver[8];
	uint32_t lock;             /* 1 CPU, 2 GPU, 4 bus, 8 crossbar */
	int32_t mhz[4];            /* CPU, GPU, bus, crossbar */
} psvsplus_profile_t;

typedef struct {               /* PSVshell (Electry): "PSVS0100" */
	char ver[8];
	int32_t mode[4];           /* 0 the game's own, 1 the manual clock */
	int32_t mhz[4];            /* CPU, GPU, bus, crossbar */
} psvshell_profile_t;

static const char *const device_names[4] = { "CPU", "GPU", "bus", "crossbar" };

static int read_profile(char *desc, int size, int mhz[4]) {
	memset(mhz, 0, 4 * sizeof(int));
	desc[0] = '\0';
	uint32_t len = 0;
	char *data = plat_read_file(PSVS_PROFILE_DIR JE_TITLEID, &len);
	if (!data)
		return 0;
	int n = snprintf(desc, size, PSVS_PROFILE_DIR JE_TITLEID);
	if (len == sizeof(psvsplus_profile_t) && memcmp(data, "PSVS0300", 8) == 0) {
		psvsplus_profile_t p;
		memcpy(&p, data, sizeof(p));
		n += snprintf(desc + n, size - n, " (PSVshellPlus): CPU %d, GPU %d, bus %d, crossbar %d MHz, locked:",
		              (int)p.mhz[0], (int)p.mhz[1], (int)p.mhz[2], (int)p.mhz[3]);
		for (int i = 0; i < 4; i++)
			if (p.lock & (1u << i))
				n += snprintf(desc + n, size - n, " %s", device_names[i]);
		if ((p.lock & 15u) == 0)
			snprintf(desc + n, size - n, " nothing");
		/* Its tracker applies all but the bus clock. */
		mhz[0] = (int)p.mhz[0];
		mhz[1] = (int)p.mhz[1];
		mhz[3] = (int)p.mhz[3];
	} else if (len == sizeof(psvshell_profile_t) && memcmp(data, "PSVS0100", 8) == 0) {
		psvshell_profile_t p;
		memcpy(&p, data, sizeof(p));
		n += snprintf(desc + n, size - n, " (PSVshell):");
		for (int i = 0; i < 4; i++) {
			if (p.mode[i] == 1)
				n += snprintf(desc + n, size - n, " %s %d MHz", device_names[i], (int)p.mhz[i]);
			else
				n += snprintf(desc + n, size - n, " %s the game's", device_names[i]);
		}
		for (int i = 0; i < 4; i++)
			mhz[i] = p.mode[i] == 1 ? (int)p.mhz[i] : 0;
	} else {
		snprintf(desc + n, size - n, " (%u bytes, a format this loader does not know)", (unsigned)len);
	}
	free(data);
	return 1;
}

/* ---- state ---- */

static volatile int clocks_ready;
static uint64_t start_us, last_check_us;
static unsigned last_mhz;
static int psvs_says_500;          /* PSVshellPlus reported 500 MHz at the last check */

unsigned clocks_last_mhz(void) {
	return last_mhz;
}

void clocks_setup(void) {
	start_us = plat_time_us();
	int sys_before = scePowerGetArmClockFrequency();
	unsigned before = clock_measure_mhz();

	char plugins[160];
	int pn = 0;
	plugins[0] = '\0';
	static const char *const kernel_plugins[] = { "PSVshellPlus_Kernel", "PSVshell", "LOLIcon" };
	int psvshell_family = 0;
	for (unsigned i = 0; i < sizeof(kernel_plugins) / sizeof(kernel_plugins[0]); i++) {
		if (i == 1 && psvs_api)
			continue;          /* a search for "PSVshell" may also find PSVshellPlus_Kernel */
		if (!kernel_module_loaded(kernel_plugins[i]))
			continue;
		pn += snprintf(plugins + pn, sizeof(plugins) - pn, "%s%s", pn ? ", " : "", kernel_plugins[i]);
		if (i < 2)
			psvshell_family = 1;
		if (i == 0)
			psvs_api = 1;
	}
	char modules[256];
	process_modules(modules, sizeof(modules));

	log_printf("[clocks] before the loader: CPU about %u MHz timed (the system reports %d MHz)", before, sys_before);
	log_printf("[clocks] overclocking plugins loaded: %s | modules in this process besides the system's: %s",
	           pn ? plugins : "none found", modules[0] ? modules : "none");

	if (psvs_api) {
		const uint32_t *w = (const uint32_t *)((uintptr_t)(void *)psvsGetClockFrequency & ~(uintptr_t)1);
		if (!psvs_stub_linked((void *)psvsGetClockFrequency) || !psvs_stub_linked((void *)psvsSetArmClockFrequency)) {
			psvs_api = 0;
			log_printf("[clocks] PSVshellPlus functions not linked (stub %08x %08x %08x %08x): only timing",
			           (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
		} else {
			psvs_clocks_t c;
			memset(&c, 0, sizeof(c));
			int r = psvsGetClockFrequency(&c);
			log_printf("[clocks] PSVshellPlus reports CPU %d, GPU %d, crossbar %d, bus %d MHz (0x%x)",
			           c.cpu, c.gpu, c.xbar, c.bus, (unsigned)r);
		}
	}

	char profile[200];
	int profile_mhz[4];
	int has_profile = read_profile(profile, sizeof(profile), profile_mhz);
	if (has_profile)
		log_printf("[clocks] profile %s", profile);
	log_printf("[clocks] the system reports bus %d, GPU %d, crossbar %d MHz before the loader",
	           scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());

	if (before >= CLOCK_OC_SEEN_MHZ) {
		log_printf("[clocks] the CPU already runs faster than %d MHz, so an overclocking plugin is at work: "
		           "the loader leaves every clock alone", CLOCK_ARM_MHZ);
	} else if (has_profile && psvshell_family) {
		log_printf("[clocks] the plugin applies that profile itself once the game is in front: "
		           "the loader leaves every clock alone");
		static const int fastest[4] = { CLOCK_ARM_MHZ, CLOCK_GPU_MHZ, CLOCK_BUS_MHZ, CLOCK_XBAR_MHZ };
		for (int i = 0; i < 4; i++)
			if (profile_mhz[i] != 0 && profile_mhz[i] < fastest[i])
				log_printf("[clocks] note: the profile keeps the %s at %d MHz; %d MHz runs the game faster",
				           device_names[i], profile_mhz[i], fastest[i]);
	} else {
		scePowerSetArmClockFrequency(CLOCK_ARM_MHZ);
		scePowerSetBusClockFrequency(CLOCK_BUS_MHZ);
		scePowerSetGpuClockFrequency(CLOCK_GPU_MHZ);
		scePowerSetGpuXbarClockFrequency(CLOCK_XBAR_MHZ);
		unsigned after = clock_measure_mhz();
		log_printf("[clocks] asked for CPU %d, bus %d, GPU %d, crossbar %d MHz: the system reports CPU %d, bus %d, "
		           "GPU %d, crossbar %d MHz; CPU about %u MHz timed",
		           CLOCK_ARM_MHZ, CLOCK_BUS_MHZ, CLOCK_GPU_MHZ, CLOCK_XBAR_MHZ,
		           scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
		           scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency(), after);
		before = after;
	}
	last_mhz = before;
	last_check_us = plat_time_us();
	clocks_ready = 1;
}

void clocks_watch(void) {
	if (!clocks_ready)
		return;
	uint64_t now = plat_time_us();
	if (now - last_check_us < 10000000ull)
		return;
	last_check_us = now;

	unsigned mhz = clock_measure_mhz();
	if (mhz == 0)
		return;            /* no clean run this time */

	int psvs_cpu = 0;
	if (psvs_api) {
		psvs_clocks_t c;
		memset(&c, 0, sizeof(c));
		if (psvsGetClockFrequency(&c) == 0)
			psvs_cpu = c.cpu;
	}

	unsigned d = mhz > last_mhz ? mhz - last_mhz : last_mhz - mhz;
	if (d >= 25 || (psvs_cpu == 500) != psvs_says_500) {
		if (psvs_api)
			log_printf("[clocks] CPU now about %u MHz timed (about %u before; %u of %u timing runs so far "
			           "interrupted by other threads); PSVshellPlus reports %d MHz",
			           mhz, last_mhz, measure_interrupted, measure_runs, psvs_cpu);
		else
			log_printf("[clocks] CPU now about %u MHz timed (about %u before; %u of %u timing runs so far "
			           "interrupted by other threads)", mhz, last_mhz, measure_interrupted, measure_runs);
	}
	last_mhz = mhz;
	psvs_says_500 = psvs_cpu == 500;

}
