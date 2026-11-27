#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "log.h"
#include "pf.h"
#include "plat.h"
#include "so_util.h"

#define PF_STACK_MAX   512          /* depth of the shadow stack */
#define PF_PROFILE_MAX 0x100000     /* profile.txt is built in one buffer of 1 MB */
#define PF_PROFILE_PATH "ux0:data/jadeempire/profile.txt"
#define PF_SLOT_SKIPS  26
#define PF_THUNK_SIZE  12           /* movw ip, #index; ldr pc, [pc]; .word entry */

/* One function behind at least one call slot. */
typedef struct {
	const char *name;       /* mangled name, from the symbol table */
	uint32_t size;          /* st_size when the module defines it */
	uint8_t lost;           /* its thunk was taken away (called too often) */
	float lost_calls;       /* calls a second when it lost the thunk */
	float lost_us;          /* self time per call then, in microseconds */
} pf_func_t;

/* The shadow stack of the game thread. The thunks (assembly below) work on
 * this layout: depth first, then one record per call in progress. */
typedef struct {
	uint32_t lr;            /* where the call returns to (the real caller) */
	uint32_t func;          /* index in pf_funcs */
	uint32_t sp;            /* stack pointer when the call started */
	uint32_t pad;
} pf_frame_t;

typedef struct {
	uint32_t depth;
	uint32_t pad[3];
	pf_frame_t frame[PF_STACK_MAX];
} pf_stack_t;

/* Shared with the assembly. */
pf_stack_t pf_stack;
uint32_t pf_game_tp = 0xffffffff;   /* TPIDRURO of the game thread (-1: none, no thread matches) */
uint32_t *pf_orig;                  /* the real function behind each thunk */
uint32_t *pf_calls_cur;             /* call counters of the kind being sampled */

/* The call slots: where they are, which function they call, and per
 * function the chain of its slots. */
static uint32_t **pf_slot;
static int *pf_slot_func;
static int *pf_slot_next;
static int *pf_func_head;
static uint32_t pf_thunks;          /* address of the thunk block */
static uint32_t *pf_hash_key;       /* function address -> index, only while building */
static int *pf_hash_val;
static const uint32_t *pf_sort_key; /* what pf_cmp orders by */
static int pf_num_slots;
static pf_func_t *pf_funcs;
static int pf_num_funcs;
static int pf_vtable_slots;

/* Per kind: calls, self samples, inclusive samples. */
static uint32_t *pf_calls[PF_KINDS];
static uint32_t *pf_self[PF_KINDS];
static uint32_t *pf_incl[PF_KINDS];
/* Per function: the sample that last counted it inclusively, and the
 * totals at the last check for functions called too often. */
static uint32_t *pf_mark;
static uint32_t *pf_prev_calls;
static uint32_t *pf_prev_self;

static uint32_t pf_loader_tp;       /* TPIDRURO of the loading thread */
static int pf_ready;                /* thunks built */
static int pf_running;              /* call slots point at the thunks */
static uint64_t pf_start_time;
static uint64_t pf_check_time;      /* last look for functions called too often */
static uint64_t pf_stop_time;
static uint32_t pf_samples[PF_KINDS];
static uint32_t pf_outside[PF_KINDS];   /* samples with no hooked call in progress */
static uint32_t pf_stack_copy[PF_STACK_MAX];
static uint32_t pf_epoch;
static uint32_t pf_last_total;
static uint32_t pf_lost_total;
static uint32_t pf_writes;

/* Calls that must stay as they are: they do not return normally, or switch
 * stacks, or belong to the unwinder. */
static const char *const pf_skip_names[PF_SLOT_SKIPS] = {
	"jmp", "exit", "abort", "throw", "Unwind", "unwind", "cxa_", "fork",
	"clone", "terminate", "__stack_chk", "raise", "signal", "kill",
	"__aeabi_", "__gnu_", "__sync_", "dl_iterate_phdr", "__errno",
	"context", "sigaction", "emutls", "pthread_self", "__android_log_assert",
	"FT_Outline_Decompose", "ft_validator_error",
};

static const char *const pf_kind_names[PF_KINDS] = {
	"exploring", "fighting", "menus, conversations and movies",
};

__asm__(
	".pushsection .text.pf_thunks,\"ax\",%progbits\n"
	".syntax unified\n"
	".thumb\n"
	".align 2\n"
	".global pf_thunk_entry\n"
	".thumb_func\n"
	".type pf_thunk_entry, %function\n"
	"pf_thunk_entry:\n"
	"	push	{r0, r1, r2, r3}\n"
	"	mrc	p15, 0, r0, c13, c0, 3\n"
	"	ldr	r1, =pf_game_tp\n"
	"	ldr	r1, [r1]\n"
	"	cmp	r0, r1\n"
	"	bne	3f\n"
	"	ldr	r1, =pf_stack\n"
	"	ldr	r2, [r1]\n"
	"	add	r0, sp, #0x10\n"
	"0:	cbz	r2, 1f\n"
	"	add.w	r3, r1, r2, lsl #4\n"
	"	ldr	r3, [r3, #8]\n"
	"	cmp	r3, r0\n"
	"	bhs	1f\n"
	"	subs	r2, #1\n"
	"	b	0b\n"
	"1:	cmp.w	r2, #0x200\n"
	"	bhs	2f\n"
	"	add.w	r3, r1, r2, lsl #4\n"
	"	str.w	lr, [r3, #0x10]\n"
	"	str.w	ip, [r3, #0x14]\n"
	"	str	r0, [r3, #0x18]\n"
	"	adds	r2, #1\n"
	"	str	r2, [r1]\n"
	"	ldr	r1, =pf_calls_cur\n"
	"	ldr	r1, [r1]\n"
	"	ldr.w	r0, [r1, ip, lsl #2]\n"
	"	adds	r0, #1\n"
	"	str.w	r0, [r1, ip, lsl #2]\n"
	"	ldr.w	lr, =pf_return_trampoline\n"
	"	b	3f\n"
	"2:	str	r2, [r1]\n"
	"3:	ldr	r1, =pf_orig\n"
	"	ldr	r1, [r1]\n"
	"	ldr.w	ip, [r1, ip, lsl #2]\n"
	"	pop	{r0, r1, r2, r3}\n"
	"	bx	ip\n"
	"	.ltorg\n"
	"	.size pf_thunk_entry, .-pf_thunk_entry\n"
	"	.align 2\n"
	"	.global pf_return_trampoline\n"
	"	.thumb_func\n"
	"	.type pf_return_trampoline, %function\n"
	"pf_return_trampoline:\n"
	"	push	{r0, r1}\n"
	"	ldr.w	ip, =pf_stack\n"
	"	ldr.w	lr, [ip]\n"
	"	add	r0, sp, #8\n"
	"0:	cmp.w	lr, #0\n"
	"	beq	2f\n"
	"	add.w	r1, ip, lr, lsl #4\n"
	"	ldr	r1, [r1, #8]\n"
	"	cmp	r1, r0\n"
	"	bhs	1f\n"
	"	sub.w	lr, lr, #1\n"
	"	b	0b\n"
	"1:	sub.w	lr, lr, #1\n"
	"	str.w	lr, [ip]\n"
	"	add.w	ip, ip, lr, lsl #4\n"
	"	ldr.w	lr, [ip, #0x10]\n"
	"	pop	{r0, r1}\n"
	"	bx	lr\n"
	"2:	pop	{r0, r1}\n"
	"	b.w	pf_lost_track\n"
	"	.ltorg\n"
	"	.size pf_return_trampoline, .-pf_return_trampoline\n"
	".popsection\n"
);

void pf_thunk_entry(void);
void pf_return_trampoline(void);

/* A return arrived with no record on the stack: the shadow stack is wrong
 * and nothing sensible can go on. */
void pf_lost_track(void) {
	log_fatal("The function profiler lost track of the game thread's calls.\n"
	          "Set Profiler=0 in settings.ini and start again.");
}

static inline uint32_t pf_tpidruro(void) {
	uint32_t v;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
	return v;
}

int pf_active(void) {
	return pf_running;
}

/* When `lr` is the trampoline's address, the call was made through a thunk
 * on the game thread: the real caller is on the top of the shadow stack. */
void *pf_caller(void *lr) {
	uint32_t addr = (uint32_t)lr;

	if ((addr | 1) != ((uint32_t)pf_return_trampoline | 1))
		return lr;
	if (pf_tpidruro() != pf_game_tp)
		return lr;
	if (pf_stack.depth - 1u < PF_STACK_MAX)
		return (void *)pf_stack.frame[pf_stack.depth - 1].lr;
	return lr;
}

/* ---- the call slots ---- */

/* Notes that `slot` calls function `func`. */
static void pf_add_slot(uint32_t *slot, int func) {
	int n = pf_num_slots++;

	pf_slot[n] = slot;
	pf_slot_func[n] = func;
	pf_slot_next[n] = pf_func_head[func];
	pf_func_head[func] = n;
}

/* Puts the real function back in every slot of `func` that still has its thunk. */
static void pf_unhook(int func) {
	int n = pf_func_head[func];

	if (n < 0)
		return;
	uint32_t thunk = (pf_thunks + func * PF_THUNK_SIZE) | 1;
	do {
		uint32_t *slot = pf_slot[n];
		if (*slot == thunk)
			*slot = pf_orig[func];
		n = pf_slot_next[n];
	} while (n >= 0);
}

/* Most frequent first. */
static int pf_cmp(const void *a, const void *b) {
	uint32_t ka = pf_sort_key[*(const int *)a];
	uint32_t kb = pf_sort_key[*(const int *)b];

	if (ka < kb)
		return 1;
	if (kb < ka)
		return -1;
	return 0;
}

/* ---- names ---- */

static const char *pf_demangle(const char *name, char *out, size_t size) {
	if (name[0] != '_' || name[1] != 'Z')
		return name;

	const unsigned char *p = (const unsigned char *)name + 2;
	const char *prefix = "";
	if (p[0] == 'T' && (p[1] == 'h' || p[1] == 'v')) {
		/* thunks: _ZThn16_N... */
		const char *us = strchr((const char *)p, '_');
		if (!us)
			return name;
		prefix = "(thunk) ";
		p = (const unsigned char *)us + 1;
	}
	int len = snprintf(out, size, "%s", prefix);

	int nested = (*p == 'N');
	if (nested) {
		p++;
		while (*p == 'r' || *p == 'V' || *p == 'K')    /* qualifiers of a member function */
			p++;
	}

	int count = 0;                      /* name parts written */
	const char *last = NULL;            /* the last source name, for constructors */
	long last_len = 0;
	int c = *p;
	while (c != 0 && len < (int)size - 1) {
		int stop = 0;                   /* a plain name ends after its first part */

		if (isdigit(c)) {
			char *end;
			long n = strtol((const char *)p, &end, 10);
			if (n < 1 || (long)strlen(end) < n)
				break;
			len += snprintf(out + len, size - len, "%s%.*s", count == 0 ? "" : "::", (int)n, end);
			last = end;
			last_len = n;
			stop = (count == -1) ? 0 : !nested;
			count++;
			p = (const unsigned char *)end + n;
		} else if (c == 'C' && p[1] - '1' < 3u && last) {
			len += snprintf(out + len, size - len, "::%.*s", (int)last_len, last);
			p += 2;
			stop = (count == -1) ? 0 : !nested;
			count++;
		} else if (c == 'D' && p[1] - '0' < 3u && last) {
			len += snprintf(out + len, size - len, "::~%.*s", (int)last_len, last);
			p += 2;
			stop = (count == -1) ? 0 : !nested;
			count++;
		} else if (c == 'I') {
			/* template arguments: skipped up to the matching E */
			len += snprintf(out + len, size - len, "<>");
			stop = (count == 0) ? 0 : !nested;
			int depth = 0;
			while (*p) {
				if (*p == 'I') {
					depth++;
				} else if (*p == 'E' && --depth == 0) {
					p++;
					break;
				}
				p++;
			}
		} else if (islower(c) && count != 0 && islower(p[1])) {
			/* operator codes such as pl, eq, ix */
			len += snprintf(out + len, size - len, "::operator%.2s", (const char *)p);
			p += 2;
			stop = (count == -1) ? 0 : !nested;
			count++;
		} else if (p[0] == 'S' && p[1] == 't' && count == 0) {
			len += snprintf(out + len, size - len, "std");
			p += 2;
			stop = !nested;
			count = 1;
		} else {
			break;
		}
		if (stop)
			break;
		c = *p;
	}
	return count != 0 ? out : name;
}

/* The game thread's calls in progress, innermost first. */
int pf_describe_stack(char *buf, int size, int max) {
	if (!pf_running || size <= 1)
		return 0;

	int len = 0;
	char tmp[0x60];
	uint32_t depth = pf_stack.depth;
	if (depth > PF_STACK_MAX)
		depth = PF_STACK_MAX;
	int shown = max < (int)depth ? max : (int)depth;

	buf[0] = '\0';
	for (int i = 0; i < shown; i++) {
		if (size - 8 <= len)
			return len;
		uint32_t func = pf_stack.frame[depth - 1 - i].func;
		const char *name = "?";
		if (func < (uint32_t)pf_num_funcs)
			name = pf_demangle(pf_funcs[func].name, tmp, sizeof(tmp));
		len += snprintf(buf + len, size - len, "%s%s", i == 0 ? "" : " < ", name);
	}
	if (max < (int)depth && size - 8 > len)
		len += snprintf(buf + len, size - len, " < ... (%u deep)", depth);
	return len;
}

/* ---- building the thunks ---- */

static void pf_free_tables(void) {
	free(pf_hash_key);
	free(pf_hash_val);
	pf_hash_key = NULL;
	pf_hash_val = NULL;
}

/* The slot of the hash table holding `key`, or the empty one where it goes. */
static uint32_t pf_hash_find(uint32_t key) {
	uint32_t h = ((key >> 1) * 0x9e3779b1u) >> 16;

	while (pf_hash_key[h] != 0 && pf_hash_key[h] != key)
		h = (h + 1) & 0xffff;
	return h;
}

typedef struct {
	uint32_t st_name;
	uint32_t st_value;
	uint32_t st_size;
	uint8_t st_info;
	uint8_t st_other;
	uint16_t st_shndx;
} pf_sym_t;

typedef struct {
	uint32_t r_offset;
	uint32_t r_info;
} pf_rel_t;

#define PF_R_ARM_ABS32      2
#define PF_R_ARM_JUMP_SLOT  0x16

void pf_init(so_module_t *core) {
	int num_plt = core->num_plt_rel;
	int num_rel = core->num_rel;
	int cap = num_plt + 0x10;           /* functions */

	pf_hash_key = calloc(0x10000, 4);
	pf_hash_val = calloc(0x10000, 4);
	pf_funcs = calloc(cap, sizeof(pf_func_t));
	pf_orig = calloc(cap, 4);
	pf_slot = calloc(num_plt + num_rel, 4);
	pf_slot_func = calloc(num_plt + num_rel, 4);
	pf_slot_next = calloc(num_plt + num_rel, 4);
	pf_func_head = malloc(cap * 4);
	if (!pf_func_head || !pf_slot_next || !pf_slot_func || !pf_slot || !pf_orig ||
	    !pf_funcs || !pf_hash_val || !pf_hash_key) {
		log_printf("[pf] out of memory: no profile");
		return;
	}

	const pf_sym_t *symtab = core->symtab;
	const pf_rel_t *plt = core->plt_rel;
	int left_alone = 0;

	/* The GOT entries of imported functions. */
	for (int i = 0; i < num_plt; i++) {
		if ((plt[i].r_info & 0xff) != PF_R_ARM_JUMP_SLOT)
			continue;
		uint32_t *slot = (uint32_t *)(core->base + plt[i].r_offset);
		uint32_t target = *slot;
		if (target == 0)
			continue;
		const pf_sym_t *sym = &symtab[plt[i].r_info >> 8];
		const char *name = core->strtab + sym->st_name;

		int skip = 0;
		for (int k = 0; k < PF_SLOT_SKIPS; k++) {
			if (strstr(name, pf_skip_names[k])) {
				skip = 1;
				break;
			}
		}
		if (skip) {
			left_alone++;
			continue;
		}

		uint32_t h = pf_hash_find(target);
		int func;
		if (pf_hash_key[h] == target && pf_hash_val[h] >= 0) {
			func = pf_hash_val[h];
		} else {
			if (pf_num_funcs >= cap)
				continue;
			func = pf_num_funcs++;
			pf_funcs[func].name = name;
			pf_funcs[func].size = sym->st_shndx ? sym->st_size : 0;
			pf_func_head[func] = -1;
			pf_orig[func] = target;
			pf_hash_key[h] = target;
			pf_hash_val[h] = func;
		}
		pf_add_slot(slot, func);
	}

	/* Virtual function tables: data words that name a function. Only the
	 * relocated read-only data is looked at. */
	const pf_rel_t *rel = core->rel;
	for (int i = 0; i < num_rel; i++) {
		if ((rel[i].r_info & 0xff) != PF_R_ARM_ABS32 || (rel[i].r_info >> 8) == 0)
			continue;
		uintptr_t addr = core->base + rel[i].r_offset;
		if (addr < core->relro_start || core->relro_end < addr + 4)
			continue;
		uint32_t target = *(uint32_t *)addr;
		if (target == 0)
			continue;
		uint32_t h = pf_hash_find(target);
		if (pf_hash_key[h] != target || pf_hash_val[h] < 0)
			continue;
		pf_add_slot((uint32_t *)addr, pf_hash_val[h]);
		pf_vtable_slots++;
	}

	/* One thunk per function, in a block that can be executed. */
	int uid = 0;
	uint32_t size = pf_num_funcs * PF_THUNK_SIZE;
	void *block = plat_alloc_block("pf_thunks", PF_THUNKS_ADDR, size, 1, &uid);
	if (!block)
		block = plat_alloc_block("pf_thunks", 0, size, 1, &uid);
	uint32_t *code = malloc(size);
	if (!code || !block) {
		log_printf("[pf] no memory for %d thunks: no profile", pf_num_funcs);
		free(code);
		return;
	}
	for (int i = 0; i < pf_num_funcs; i++) {
		uint32_t movw_lo = 0xf240 | ((i >> 11) & 1) << 10 | ((i >> 12) & 0xf);
		uint32_t movw_hi = ((i >> 8) & 7) << 12 | 12 << 8 | (i & 0xff);   /* movw ip, #i */
		code[i * 3] = movw_lo | movw_hi << 16;
		code[i * 3 + 1] = 0xf000f8df;                                   /* ldr.w pc, [pc, #0] */
		code[i * 3 + 2] = (uint32_t)pf_thunk_entry | 1;
	}
	plat_text_write(block, code, size);
	plat_flush_caches(block, size);
	free(code);
	pf_thunks = (uint32_t)block;

	for (int i = 0; i < PF_KINDS; i++) {
		pf_calls[i] = calloc(pf_num_funcs, 4);
		pf_self[i] = calloc(pf_num_funcs, 4);
		pf_incl[i] = calloc(pf_num_funcs, 4);
		if (!pf_calls[i] || !pf_self[i] || !pf_incl[i]) {
			log_printf("[pf] out of memory: no profile");
			return;
		}
	}
	pf_mark = calloc(pf_num_funcs, 4);
	pf_prev_calls = calloc(pf_num_funcs, 4);
	pf_prev_self = calloc(pf_num_funcs, 4);
	if (!pf_prev_self || !pf_prev_calls || !pf_mark) {
		log_printf("[pf] out of memory: no profile");
		return;
	}

	pf_calls_cur = pf_calls[PF_KINDS - 1];
	pf_loader_tp = pf_tpidruro();
	pf_free_tables();
	pf_ready = 1;
	log_printf("[pf] ready: %d functions behind %d call slots (%d of them in virtual function tables), %d slots left alone",
	           pf_num_funcs, pf_num_slots, pf_vtable_slots, left_alone);
}

/* Switches the call slots to the thunks. The thread that calls this is the
 * game thread (its TPIDRURO is what the thunks look for). */
void pf_start(void) {
	if (!pf_ready || pf_running)
		return;

	uint32_t tp = pf_tpidruro();
	if (tp == 0 || tp == pf_loader_tp) {
		log_printf("[pf] threads cannot be told apart (TPIDRURO 0x%x here, 0x%x on the loading thread): no profile",
		           tp, pf_loader_tp);
		pf_ready = 0;
		return;
	}
	pf_stack.depth = 0;
	pf_game_tp = tp;

	int changed = 0;
	for (int i = 0; i < pf_num_slots; i++) {
		int func = pf_slot_func[i];
		if (pf_funcs[func].lost)
			continue;
		if (*pf_slot[i] == pf_orig[func])
			*pf_slot[i] = (pf_thunks + func * PF_THUNK_SIZE) | 1;
		else
			changed++;
	}
	if (changed)
		log_printf("[pf] %d call slots changed since start-up were left alone", changed);

	pf_start_time = plat_time_us();
	pf_running = 1;
	pf_check_time = pf_start_time;
	log_printf("[pf] profiling the game thread (TPIDRURO 0x%x)", tp);
}

void pf_stop(void) {
	if (!pf_running)
		return;
	for (int i = 0; i < pf_num_funcs; i++)
		pf_unhook(i);
	pf_running = 0;
	pf_stop_time = plat_time_us();
	log_printf("[pf] profile stopped: every call slot points at its function again");
}

/* ---- sampling ---- */

/* Called by the sampling thread every millisecond while the profile runs. */
void pf_sample(int kind) {
	if (!pf_running)
		return;

	if (pf_calls_cur != pf_calls[kind])
		pf_calls_cur = pf_calls[kind];
	pf_samples[kind]++;

	uint32_t depth = pf_stack.depth;
	if (depth == 0) {
		pf_outside[kind]++;
		return;
	}
	if (depth > PF_STACK_MAX)
		depth = PF_STACK_MAX;

	/* Copy first: the game thread goes on while we count. */
	for (uint32_t i = 0; i < depth; i++)
		pf_stack_copy[i] = pf_stack.frame[i].func;

	uint32_t innermost = pf_stack_copy[depth - 1];
	if (innermost < (uint32_t)pf_num_funcs)
		pf_self[kind][innermost]++;

	/* Inclusive: once per function however often it is on the stack. */
	uint32_t epoch = ++pf_epoch;
	for (uint32_t i = 0; i < depth; i++) {
		uint32_t func = pf_stack_copy[i];
		if (func < (uint32_t)pf_num_funcs && pf_mark[func] != epoch) {
			pf_mark[func] = epoch;
			pf_incl[kind][func]++;
		}
	}
}

/* ---- profile.txt ---- */

/* Appends to the profile buffer while there is room. */
#define PF_PRINTF(buf, len, ...) \
	do { \
		if ((len) < PF_PROFILE_MAX) \
			(len) += snprintf((buf) + (len), PF_PROFILE_MAX - (len), __VA_ARGS__); \
	} while (0)

static void pf_drop_hot_functions(uint64_t now, uint32_t total) {
	double seconds = (double)(now - pf_check_time) / 1000000.0;
	uint32_t new_samples = total - pf_last_total;
	int n = pf_num_funcs;

	if (seconds < 5.0 || new_samples == 0)
		return;

	int *hot = malloc(n * 4);
	uint32_t *rate = malloc(n * 4);
	if (hot && rate) {
		/* microseconds of game thread time per sample */
		double us_per_sample = seconds * 1000000.0 / (double)new_samples;
		double counted = 0;     /* calls a second of the functions that keep their thunk */
		int num_hot = 0;

		for (int i = 0; i < n; i++) {
			uint32_t calls = pf_calls[0][i] + pf_calls[1][i] + pf_calls[2][i];
			uint32_t calls_new = calls - pf_prev_calls[i];
			uint32_t self = pf_self[0][i] + pf_self[1][i] + pf_self[2][i];
			uint32_t self_old = pf_prev_self[i];

			pf_prev_calls[i] = calls;
			pf_prev_self[i] = self;
			rate[i] = (uint32_t)((double)calls_new / seconds);
			if (pf_funcs[i].lost)
				continue;
			counted += (double)rate[i];
			if (rate[i] >= 2000) {
				double us = (double)(self - self_old) * us_per_sample;
				if (calls_new != 0)
					us /= (double)calls_new;
				pf_funcs[i].lost_us = (float)us;
				hot[num_hot++] = i;
			}
		}
		pf_sort_key = rate;
		qsort(hot, num_hot, 4, pf_cmp);

		int dropped = 0;
		for (int k = 0; k < num_hot; k++) {
			pf_func_t *f = &pf_funcs[hot[k]];
			if (f->lost_us < 1.0f || (counted > 250000.0 && f->lost_us < 3.0f)) {
				f->lost = 1;
				dropped++;
				f->lost_calls = (float)rate[hot[k]];
				pf_unhook(hot[k]);
				counted -= (double)rate[hot[k]];
			}
		}
		pf_check_time = now;
		pf_last_total = total;
		pf_lost_total += dropped;
		if (dropped)
			log_printf("[pf] %d functions called too often to measure lost their thunks (%d so far); %.0f calls a second still counted",
			           dropped, pf_lost_total, counted);
	}
	free(hot);
	free(rate);
}

/* One list of profile.txt: the functions whose `key` count is at least
 * 1/divisor of the samples, most first. */
static void pf_write_list(char *buf, int *plen, int kind, int by_incl, uint32_t samples,
                          uint32_t frames, int *order) {
	int len = *plen;
	const uint32_t *key = by_incl ? pf_incl[kind] : pf_self[kind];
	uint32_t scale = by_incl ? 2000 : 10000;
	int limit = by_incl ? 300 : 500;
	int count = 0;

	pf_sort_key = key;
	for (int i = 0; i < pf_num_funcs; i++) {
		if ((uint64_t)key[i] * scale >= samples)
			order[count++] = i;
	}
	qsort(order, count, 4, pf_cmp);

	if (by_incl)
		PF_PRINTF(buf, len, "\n-- by %s\n  self%%  incl%%    calls  function\n", "inclusive time (0.05% and up)");
	else
		PF_PRINTF(buf, len, "\n-- by %s\n  self%%  incl%%    calls  function\n", "self time (0.01% and up)");

	if (count > limit)
		count = limit;
	for (int i = 0; i < count; i++) {
		if (len + 0x400 >= PF_PROFILE_MAX)
			break;
		int f = order[i];
		char tmp[0xa0];
		const char *name = pf_demangle(pf_funcs[f].name, tmp, sizeof(tmp));
		if (len < PF_PROFILE_MAX) {
			double self_pct = (double)pf_self[kind][f] * 100.0 / (double)samples;
			double incl_pct = (double)pf_incl[kind][f] * 100.0 / (double)samples;
			double calls = 0;
			if (frames != 0)
				calls = (double)pf_calls[kind][f] / (double)frames;
			PF_PRINTF(buf, len, "%6.2f %6.2f %8.1f  %s%s", self_pct, incl_pct, calls,
			          pf_funcs[f].lost ? "*" : "", name);
			if (name != pf_funcs[f].name)
				PF_PRINTF(buf, len, "  [%s]", pf_funcs[f].name);
			PF_PRINTF(buf, len, "\n");
		}
	}
	*plen = len;
}

void pf_write_profile(unsigned seconds, const uint32_t frames[PF_KINDS]) {
	if (!pf_ready)
		return;

	uint32_t total = pf_samples[0] + pf_samples[1] + pf_samples[2];
	if (pf_running)
		pf_drop_hot_functions(plat_time_us(), total);

	/* While the profile runs, only every third call writes the file. */
	pf_writes++;
	if (pf_writes % 3 != 0 && pf_running)
		return;

	char *buf = malloc(PF_PROFILE_MAX);
	int *order = malloc(pf_num_funcs * 4);
	if (order && buf) {
		uint64_t end = pf_running ? plat_time_us() : pf_stop_time;
		double elapsed = (double)(end - pf_start_time) / 1000000.0;
		int len;

		len = snprintf(buf, PF_PROFILE_MAX,
		               "Jade Empire for PS Vita %s: where the game thread's time goes, %.0f s profiled, %u s of it exploring or fighting.\n",
		               JE_VERSION, elapsed, seconds);
		PF_PRINTF(buf, len, "self: time in the function's own code (and calls to it not made through a call slot).\n");
		PF_PRINTF(buf, len, "incl: time in the function and everything it called. calls: per frame.\n");
		PF_PRINTF(buf, len, "Functions marked * were called so often that from the time shown on, their time counts in their callers.\n");

		for (int kind = 0; kind < PF_KINDS; kind++) {
			uint32_t samples = pf_samples[kind];
			if (samples < 200)
				continue;
			double about = total ? elapsed * samples / total : 0;   /* seconds spent in this kind */
			double fps = about > 0 ? frames[kind] / about : 0;
			double outside = (double)pf_outside[kind] * 100.0 / samples;

			PF_PRINTF(buf, len,
			          "\n== %s: %u samples, about %.0f s, %u frames (%.1f fps); outside every hooked call %.1f%%\n",
			          pf_kind_names[kind], samples, about, frames[kind], fps, outside);
			pf_write_list(buf, &len, kind, 0, samples, frames[kind], order);
			pf_write_list(buf, &len, kind, 1, samples, frames[kind], order);
		}

		PF_PRINTF(buf, len, "\n== functions that lost their thunks (calls a second, self time per call then)\n");
		for (int i = 0; i < pf_num_funcs; i++) {
			if (pf_funcs[i].lost && len < PF_PROFILE_MAX)
				PF_PRINTF(buf, len, "%9.0f %6.2f us  %s\n", (double)pf_funcs[i].lost_calls,
				          (double)pf_funcs[i].lost_us, pf_funcs[i].name);
		}
		if (len > PF_PROFILE_MAX)
			len = PF_PROFILE_MAX;
		if (plat_write_file(PF_PROFILE_PATH, buf, len) != 0)
			log_printf("[pf] profile.txt could not be written");
	}
	free(buf);
	free(order);

	/* A short summary in the log: the top functions of each kind. */
	order = malloc(pf_num_funcs * 4);
	if (!order)
		return;
	for (int kind = 0; kind < PF_KINDS; kind++) {
		uint32_t samples = pf_samples[kind];
		if (samples < 1000)
			continue;
		for (int i = 0; i < pf_num_funcs; i++)
			order[i] = i;
		pf_sort_key = pf_self[kind];
		qsort(order, pf_num_funcs, 4, pf_cmp);

		char line[0x400];
		int len = snprintf(line, sizeof(line), "[pf] %s, %u samples, self time:", pf_kind_names[kind], samples);
		if (len < 0x39c) {
			const char *sep = "";
			int i = 0;
			do {
				char tmp[0x50];
				double pct = (double)pf_self[kind][order[i]] * 100.0 / (double)samples;
				const char *name = pf_demangle(pf_funcs[order[i]].name, tmp, sizeof(tmp));
				len += snprintf(line + len, sizeof(line) - len, "%s %.1f%% %s", sep, pct, name);
				sep = ",";
				i++;
			} while (i != 10 && len <= 0x39b);
		}
		log_printf("%s", line);
	}
	free(order);
}
