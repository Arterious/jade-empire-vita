#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <elf.h>
#include <reent.h>
#include <unistd.h>
#include <psp2/kernel/processmgr.h>

#include "bionic.h"
#include "heap.h"
#include "sndcache.h"
#include "log.h"
#include "pf.h"
#include "plat.h"
#include "so_util.h"
#include "usercfg.h"

#define TRACK_MIN_SIZE   0x4000     /* 16 KB */
#define TRACK_SLOTS      0x10000
#define TRACK_MAX_LIVE   0xc000
#define TRACK_CALLERS    0x200      /* distinct callers a report can list */
#define REPORT_LINES     16
#define REPORT_STEP      0x1000000  /* a report when the heap moved by 16 MB */

typedef struct {
	uintptr_t addr;         /* 0 = free slot */
	uint32_t size;
	void *caller;
	uint32_t flags;         /* HEAP_TEXTURE_SOURCE, HEAP_BUFFER_SOURCE */
} track_t;

/* One line of the report: what one caller holds. */
typedef struct {
	void *caller;
	uint32_t pad;
	uint64_t bytes;
	uint32_t count;
	uint32_t largest;
	uint64_t texture_bytes;
	uint64_t buffer_bytes;
} caller_sum_t;

static int track_ready;
static plat_mutex_t track_mutex;
static uint32_t track_live;                 /* entries in the table */
static uint32_t track_dropped;              /* blocks the full table could not take */
static uint64_t track_bytes;                /* their total size */
static uint64_t report_last_in_use;         /* heap in use at the last report */
static track_t track_table[TRACK_SLOTS];
static caller_sum_t sums[TRACK_CALLERS];

/* The real operator new functions of libc++, set by heap_hook_new. */
static void *(*real_new_nothrow)(size_t, const void *);
static void *(*real_new_array)(size_t);
static void *(*real_new)(size_t);
static void *(*real_new_array_nothrow)(size_t, const void *);

extern ssize_t __real__read_r(struct _reent *r, int fd, void *buf, size_t n);
extern off_t __real__lseek_r(struct _reent *r, int fd, off_t pos, int whence);

ssize_t __wrap__read_r(struct _reent *r, int fd, void *buf, size_t n) {
	uint64_t t0 = sceKernelGetProcessTimeWide();
	ssize_t got = __real__read_r(r, fd, buf, n);
	uint64_t us = sceKernelGetProcessTimeWide() - t0;

	g_io.card_us += us;
	if (us > g_io.card_slowest_us)
		g_io.card_slowest_us = (uint32_t)us;
	if (got > 0)
		g_io.card_bytes += got;
	g_io.card_reads++;
	return got;
}

off_t __wrap__lseek_r(struct _reent *r, int fd, off_t pos, int whence) {
	g_io.card_seeks++;
	return __real__lseek_r(r, fd, pos, whence);
}

static void track_init(void) {
	if (!track_ready) {
		plat_mutex_init(&track_mutex, "je_memtrack");
		track_ready = 1;
	}
}

/* Fibonacci hashing of the block address (blocks are 16 byte aligned). */
static inline uint32_t track_hash(uintptr_t addr) {
	return ((uint32_t)(addr >> 4) * 0x9e3779b1u) >> 16;
}

void memtrack_add(void *p, size_t n, void *caller) {
	if (!p || n < TRACK_MIN_SIZE)
		return;
	track_init();
	plat_mutex_lock(&track_mutex);
	if (track_live < TRACK_MAX_LIVE) {
		uint32_t i = track_hash((uintptr_t)p);
		while (track_table[i].addr != 0) {
			if (track_table[i].addr == (uintptr_t)p) {
				/* the same address again (the free was missed): replace it */
				track_bytes -= track_table[i].size;
				goto store;
			}
			i = (i + 1) & (TRACK_SLOTS - 1);
		}
		track_live++;
store:
		track_bytes += n;
		track_table[i].addr = (uintptr_t)p;
		track_table[i].flags = 0;
		track_table[i].caller = caller;
		track_table[i].size = n;
	} else {
		track_dropped++;
	}
	plat_mutex_unlock(&track_mutex);
}

size_t memtrack_take(void *p, void **caller) {
	if (!p || track_live == 0)
		return 0;
	track_init();
	plat_mutex_lock(&track_mutex);
	uint32_t i = track_hash((uintptr_t)p);
	while (track_table[i].addr != 0) {
		if (track_table[i].addr != (uintptr_t)p) {
			i = (i + 1) & (TRACK_SLOTS - 1);
			continue;
		}
		uint32_t size = track_table[i].size;
		if (caller)
			*caller = track_table[i].caller;
		track_bytes -= size;
		track_live--;

		/* Delete by shifting later entries of the probe run back, so that
		 * lookups never need tombstones. */
		uint32_t hole = i;
		track_table[hole].addr = 0;
		uint32_t j = hole;
		for (;;) {
			j = (j + 1) & (TRACK_SLOTS - 1);
			if (track_table[j].addr == 0) {
				plat_mutex_unlock(&track_mutex);
				return size;
			}
			uint32_t home = track_hash(track_table[j].addr);
			int stays = (hole <= j) ? (hole < home && home <= j) : (hole < home || home <= j);
			if (stays)
				continue;
			track_table[hole] = track_table[j];
			track_table[j].addr = 0;
			hole = j;
		}
	}
	plat_mutex_unlock(&track_mutex);
	return 0;
}

void memtrack_remove(void *p) {
	memtrack_take(p, NULL);
}

/* Marks a tracked block as holding texture or buffer source data. */
void heap_mark(void *p, uint32_t flags) {
	if (!p || track_live == 0)
		return;
	track_init();
	plat_mutex_lock(&track_mutex);
	uint32_t i = track_hash((uintptr_t)p);
	while (track_table[i].addr != 0) {
		if (track_table[i].addr == (uintptr_t)p) {
			track_table[i].flags |= flags;
			break;
		}
		i = (i + 1) & (TRACK_SLOTS - 1);
	}
	plat_mutex_unlock(&track_mutex);
}

static int caller_cmp(const void *a, const void *b) {
	uint64_t x = ((const caller_sum_t *)a)->bytes;
	uint64_t y = ((const caller_sum_t *)b)->bytes;
	return x < y ? 1 : (y < x ? -1 : 0);    /* biggest first */
}

/* "module.so + 0xOFFSET (function + 0xOFFSET)" for a game code address. */
static void describe_caller(char *out, int size, uintptr_t addr) {
	so_module_t *m = so_find_by_addr(addr);
	if (!m) {
		snprintf(out, size, "0x%08x", addr);
		return;
	}
	uint32_t off = addr - m->base;
	const Elf32_Sym *sym = m->symtab;
	if (sym) {
		for (uint32_t i = 0; i < m->num_syms; i++, sym++) {
			uint32_t value = sym->st_value & ~1u;   /* thumb bit */
			if ((sym->st_info & 0xf) == STT_FUNC && sym->st_value != 0 && sym->st_size != 0 &&
			    value <= off && off < value + sym->st_size) {
				const char *name = m->strtab + sym->st_name;
				if (name) {
					snprintf(out, size, "%s + 0x%x (%s + 0x%x)", m->name, off, name, off - value);
					return;
				}
				break;
			}
		}
	}
	snprintf(out, size, "%s + 0x%x", m->name, off);
}

void heap_report(const char *tag, int force) {
	struct mallinfo mi = mallinfo();
	uint32_t in_use = mi.uordblks;

	if (!force) {
		uint64_t moved = in_use > report_last_in_use ? in_use - report_last_in_use
		                                             : report_last_in_use - in_use;
		if (moved < REPORT_STEP)
			return;
	}
	report_last_in_use = in_use;

	track_init();
	plat_mutex_lock(&track_mutex);
	uint64_t tracked = 0, texture_bytes = 0, buffer_bytes = 0;
	uint32_t tracked_count = 0, texture_count = 0, buffer_count = 0;
	uint32_t nsums = 0, unlisted = 0;

	for (uint32_t i = 0; i < TRACK_SLOTS; i++) {
		const track_t *t = &track_table[i];
		if (t->addr == 0)
			continue;
		tracked_count++;
		tracked += t->size;
		int tex = (t->flags & HEAP_TEXTURE_SOURCE) != 0;
		int buf = (t->flags & HEAP_BUFFER_SOURCE) != 0;
		if (tex) {
			texture_bytes += t->size;
			texture_count++;
		}
		if (buf) {
			buffer_bytes += t->size;
			buffer_count++;
		}

		uint32_t s = 0;
		while (s < nsums && sums[s].caller != t->caller)
			s++;
		if (s == nsums) {
			if (nsums == TRACK_CALLERS) {
				unlisted++;
				continue;
			}
			memset(&sums[nsums], 0, sizeof(sums[0]));
			sums[nsums].caller = t->caller;
			nsums++;
		}
		sums[s].bytes += t->size;
		sums[s].count++;
		if (sums[s].largest < t->size)
			sums[s].largest = t->size;
		if (tex)
			sums[s].texture_bytes += t->size;
		if (buf)
			sums[s].buffer_bytes += t->size;
	}
	uint32_t dropped = track_dropped;
	plat_mutex_unlock(&track_mutex);

	qsort(sums, nsums, sizeof(sums[0]), caller_cmp);

	uint32_t rest = in_use >= tracked ? (uint32_t)((in_use - tracked) >> 10) : 0;
	log_printf("[heap] %s: %u KB in use; blocks of %u KB or more: %u KB in %u (texture sources %u KB in %u, buffer sources %u KB in %u); the rest %u KB%s",
	           tag, in_use >> 10, TRACK_MIN_SIZE >> 10, (uint32_t)(tracked >> 10), tracked_count,
	           (uint32_t)(texture_bytes >> 10), texture_count, (uint32_t)(buffer_bytes >> 10),
	           buffer_count, rest, dropped ? " (tracking table was full at times)" : "");

	for (uint32_t i = 0; i < nsums && i < REPORT_LINES; i++) {
		char where[200];
		describe_caller(where, sizeof(where), (uintptr_t)sums[i].caller);
		log_printf("[heap]   %6u KB in %4u (largest %u KB%s%s) from %s", (uint32_t)(sums[i].bytes >> 10),
		           sums[i].count, sums[i].largest >> 10, sums[i].texture_bytes ? ", textures" : "",
		           sums[i].buffer_bytes ? ", buffers" : "", where);
	}
	if (unlisted)
		log_printf("[heap]   (%u blocks from further callers not listed)", unlisted);
}

/* ---- the game thread's block cache (heap.h) ---- */

#define HC_CLASSES 64          /* usable sizes 8 to 519 in 8 byte steps */
#define HC_DEPTH   32

static int hc_on;
static void *hc_blocks[HC_CLASSES][HC_DEPTH];
static uint8_t hc_count[HC_CLASSES];
static uint32_t hc_hits, hc_kept;

int prof_track_locks(void);    /* prof.c: 1 on the game thread */

void heap_cache_init(void) {
	hc_on = cfg_get_int("HeapCache", 1) != 0;
	log_printf("[heap] the game thread's block cache is %s", hc_on ? "on (HeapCache=1)" : "off (HeapCache=0)");
}

/* A block whose usable size is at least n: class (n + 7) / 8 holds blocks of
 * usable size 8 * class to 8 * class + 7. */
void *heap_cache_get(size_t n) {
	if (!hc_on || n == 0 || n > (HC_CLASSES - 1) * 8 || !prof_track_locks())
		return NULL;
	uint32_t c = (uint32_t)(n + 7) >> 3;
	uint32_t k = hc_count[c];
	if (k == 0)
		return NULL;
	hc_count[c] = (uint8_t)(k - 1);
	hc_hits++;
	return hc_blocks[c][k - 1];
}

int heap_cache_put(void *p, size_t usable) {
	if (!hc_on || usable < 8 || usable >= HC_CLASSES * 8 || !prof_track_locks())
		return 0;
	uint32_t c = (uint32_t)usable >> 3;
	uint32_t k = hc_count[c];
	if (k >= HC_DEPTH)
		return 0;
	hc_blocks[c][k] = p;
	hc_count[c] = (uint8_t)(k + 1);
	hc_kept++;
	return 1;
}

void heap_cache_stats(uint32_t *hits, uint32_t *kept) {
	*hits = hc_hits;
	*kept = hc_kept;
}

#define SCENE_RESERVE_SIZE (4u << 20)
static void *scene_reserve;

void *heap_retry_malloc(size_t size) {
	uint32_t freed = sndcache_trim_pressure();
	void *block = freed ? malloc(size) : NULL;
	if (!block && size >= (1u << 20) && size <= SCENE_RESERVE_SIZE) {
		block = __atomic_exchange_n(&scene_reserve, NULL, __ATOMIC_ACQ_REL);
		if (block && size < SCENE_RESERVE_SIZE) {
			void *smaller = realloc(block, size);
			if (smaller)
				block = smaller;
		}
	}
	log_printf("[heap] pressure: requested %u bytes, evicted %u idle PCM bytes, %s",
	           (unsigned)size, freed, block ? "recovered" : "still unavailable");
	return block;
}

static void *tracked_new(size_t n, void *caller) {
	g_heap_allocs++;
	void *p = heap_cache_get(n);
	if (p)
		return p;
	p = malloc(n ? n : 1);
	if (!p && n >= TRACK_MIN_SIZE)
		p = heap_retry_malloc(n);
	if (p)
		memtrack_add(p, n, caller);
	return p;
}

static void *new_nothrow_hook(size_t n, const void *nt) {
	void *caller = pf_caller(__builtin_return_address(0));
	g_heap_allocs++;
	void *p = malloc(n ? n : 1);
	if (!p && n >= TRACK_MIN_SIZE)
		p = heap_retry_malloc(n);
	if (!p) {
		log_printf("[mem] operator new(%u, nothrow) FAILED", (unsigned)n);
		if (real_new_nothrow)
			return real_new_nothrow(n, nt);
	} else {
		memtrack_add(p, n, caller);
	}
	return p;
}

static void *new_array_hook(size_t n) {
	void *caller = pf_caller(__builtin_return_address(0));
	void *p = tracked_new(n, caller);
	return p ? p : real_new_array(n);
}

static void *new_hook(size_t n) {
	void *caller = pf_caller(__builtin_return_address(0));
	void *p = tracked_new(n, caller);
	return p ? p : real_new(n);
}

static void *new_array_nothrow_hook(size_t n, const void *nt) {
	void *caller = pf_caller(__builtin_return_address(0));
	g_heap_allocs++;
	void *p = malloc(n ? n : 1);
	if (!p && n >= TRACK_MIN_SIZE)
		p = heap_retry_malloc(n);
	if (!p) {
		log_printf("[mem] operator new[](%u, nothrow) FAILED", (unsigned)n);
		if (real_new_array_nothrow)
			return real_new_array_nothrow(n, nt);
	} else {
		memtrack_add(p, n, caller);
	}
	return p;
}

/* Points the libraries' operator new imports (not libc++ itself, which keeps
 * its own) at the hooks above. */
void heap_hook_new(void) {
	void *reserve = malloc(SCENE_RESERVE_SIZE);
	__atomic_store_n(&scene_reserve, reserve, __ATOMIC_RELEASE);
	log_printf("[heap] 4 MiB scene allocation reserve: %s", reserve ? "ready" : "unavailable");
	real_new = so_symbol_any("_Znwj");
	real_new_array = so_symbol_any("_Znaj");
	real_new_nothrow = so_symbol_any("_ZnwjRKSt9nothrow_t");
	real_new_array_nothrow = so_symbol_any("_ZnajRKSt9nothrow_t");
	if (!real_new || !real_new_array) {
		log_printf("[heap] operator new not found in the libraries: C++ allocations will show as libc++");
		return;
	}
	int patched = 0;
	for (so_module_t *m = so_first(); m; m = m->next) {
		if (strcmp(m->name, "libc++_shared.so") == 0)
			continue;
		patched += so_patch_import(m, "_Znwj", new_hook);
		patched += so_patch_import(m, "_Znaj", new_array_hook);
		if (real_new_nothrow)
			patched += so_patch_import(m, "_ZnwjRKSt9nothrow_t", new_nothrow_hook);
		if (real_new_array_nothrow)
			patched += so_patch_import(m, "_ZnajRKSt9nothrow_t", new_array_nothrow_hook);
	}
	log_printf("[heap] operator new: %d import slots now record their callers", patched);
}
