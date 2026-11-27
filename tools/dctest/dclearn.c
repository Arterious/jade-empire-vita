#include <elf.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../../loader/so_util.h"
#include "../../loader/plat.h"
#include "../../loader/dc_insn.h"

#define B 0x40000000u

/* ---- stubs for what directcall.c uses ---- */
void log_printf(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}
int cfg_get_int(const char *key, int def) {
	(void)key;
	return def;
}
int plat_mutex_init(plat_mutex_t *m, const char *name) { (void)name; m->ok = 1; return 0; }
static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
void plat_mutex_lock(plat_mutex_t *m) { (void)m; pthread_mutex_lock(&big); }
void plat_mutex_unlock(plat_mutex_t *m) { (void)m; pthread_mutex_unlock(&big); }
int plat_signal_init(plat_signal_t *s, const char *name) { (void)name; s->id = 1; return 0; }
void plat_signal_raise(plat_signal_t *s) { (void)s; }
void plat_signal_wait(plat_signal_t *s, uint32_t us) { (void)s; usleep(us > 2000 ? 2000 : us); }
uint64_t plat_time_us(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000;
}
void plat_sleep_us(uint32_t us) { usleep(us); }
static int writes;
void plat_text_write(void *dst, const void *src, uint32_t len) { memcpy(dst, src, len); writes++; }
void plat_flush_caches(const void *p, uint32_t len) { (void)p; (void)len; }
int64_t plat_file_size(const char *path) { (void)path; return -1; }
void plat_delete_file(const char *path) { (void)path; }
int plat_trial_found(const char *path) { (void)path; return 0; }
int plat_trial_begin(const char *path) { (void)path; return 0; }
int plat_write_file(const char *path, const void *buf, uint32_t len) { (void)path; (void)buf; (void)len; return 0; }
typedef struct { void (*fn)(void *); void *arg; } start_t;
static void *runner(void *p) { start_t *s = p; s->fn(s->arg); return NULL; }
int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high) {
	(void)name; (void)stack; (void)high;
	static start_t s;
	s.fn = entry;
	s.arg = arg;
	pthread_t t;
	return pthread_create(&t, NULL, runner, &s) == 0 ? 0 : -1;
}
void dc_trampoline(void) {}
static so_module_t *only;
so_module_t *so_first(void) { return only; }
static void set_only(so_module_t *m) { only = m; }

void dc_init(so_module_t *core);
void dc_slot_hooked(uintptr_t slot);
void dc_report(void);
uint32_t dc_learn(uint32_t slot, uint32_t lr);

static uint32_t text_size, lo, hi;
static uint32_t *want;        /* per slot: the function */
static uint32_t *stubs;       /* per slot: its stub */
static uint32_t nsites, *sites;
static volatile int bad_returns;

static void *player(void *arg) {
	int which = (int)(intptr_t)arg;
	for (int round = 0; round < 3; round++) {
		for (uint32_t i = which; i < nsites; i += 2) {
			uint32_t site = sites[i];
			uint32_t hw1 = *(uint16_t *)site, hw2 = *(uint16_t *)(site + 2);
			/* the PLT stub this site calls, if it still calls one */
			if ((hw1 & 0xf800) != 0xf000 || (hw2 & 0xd001) != 0xc000)
				continue;   /* made direct already: the trampoline is not reached from here */
			uint32_t to = ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(hw1, hw2);
			uint32_t slot = plt_stub_slot(to);
			if (slot < lo || slot > hi)
				continue;
			uint32_t idx = (slot - lo) / 4;
			/* the PLT stub loads the slot: only slots pointing at the trampoline reach dc_learn */
			if (*(volatile uint32_t *)slot != (uint32_t)(uintptr_t)dc_trampoline)
				continue;
			uint32_t got = dc_learn(slot, (site + 4) | 1);
			if (got != want[idx])
				bad_returns++;
		}
		usleep(20000);
	}
	return NULL;
}

int main(int argc, char **argv) {
	if (argc < 3)
		return 2;
	FILE *f = fopen(argv[1], "rb");
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *file = malloc(n);
	if (fread(file, 1, n, f) != (size_t)n)
		return 2;
	fclose(f);
	Elf32_Ehdr *eh = (Elf32_Ehdr *)file;
	Elf32_Phdr *ph = (Elf32_Phdr *)(file + eh->e_phoff);
	uint32_t data_va = 0, data_off = 0, data_fsz = 0, data_msz = 0;
	Elf32_Dyn *dyn = NULL;
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD && ph[i].p_vaddr == 0)
			text_size = ph[i].p_filesz;
		else if (ph[i].p_type == PT_LOAD) {
			data_va = ph[i].p_vaddr; data_off = ph[i].p_offset; data_fsz = ph[i].p_filesz; data_msz = ph[i].p_memsz;
		} else if (ph[i].p_type == PT_DYNAMIC)
			dyn = (Elf32_Dyn *)(file + ph[i].p_offset);
	}
	uint32_t span = (data_va + data_msz + 0xfff) & ~0xfffu;
	uint8_t *mem = mmap((void *)B, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (mem != (uint8_t *)B)
		return 2;
	memcpy(mem, file, text_size);
	memcpy(mem + data_va, file + data_off, data_fsz);
	Elf32_Sym *syms = NULL;
	const char *str = NULL;
	Elf32_Rel *jmprel = NULL;
	uint32_t jmpsz = 0;
	for (Elf32_Dyn *d = dyn; d->d_tag != DT_NULL; d++) {
		if (d->d_tag == DT_SYMTAB) syms = (Elf32_Sym *)(mem + d->d_un.d_ptr);
		if (d->d_tag == DT_STRTAB) str = (const char *)(mem + d->d_un.d_ptr);
		if (d->d_tag == DT_JMPREL) jmprel = (Elf32_Rel *)(mem + d->d_un.d_ptr);
		if (d->d_tag == DT_PLTRELSZ) jmpsz = d->d_un.d_val;
	}
	(void)str;
	int nrel = jmpsz / sizeof(Elf32_Rel);
	lo = 0xffffffff;
	hi = 0;
	for (int i = 0; i < nrel; i++) {
		uint32_t a = B + jmprel[i].r_offset;
		if (a < lo) lo = a;
		if (a > hi) hi = a;
	}
	uint32_t nslots = (hi - lo) / 4 + 1;
	want = calloc(nslots, 4);
	stubs = calloc(nslots, 4);
	/* as so_link leaves them: own functions resolved, imports somewhere else */
	for (int i = 0; i < nrel; i++) {
		uint32_t a = B + jmprel[i].r_offset;
		Elf32_Sym *s = &syms[ELF32_R_SYM(jmprel[i].r_info)];
		uint32_t v = (s->st_shndx != SHN_UNDEF && s->st_value != 0 && (s->st_value & ~1u) < text_size)
		             ? B + s->st_value : 0x81000001u;
		*(uint32_t *)a = v;
		want[(a - lo) / 4] = v;
	}
	/* a pristine copy of the code to compare with */
	uint8_t *orig = malloc(text_size);
	memcpy(orig, mem, text_size);

	so_module_t m;
	memset(&m, 0, sizeof(m));
	m.base = B;
	m.text_base = B;
	m.text_size = text_size;
	m.plt_rel = jmprel;
	m.num_plt_rel = nrel;
	set_only(&m);
	dc_init(&m);

	/* the call sites a linear sweep finds (with some data among them) */
	sites = malloc(200000 * 4);
	for (uint32_t site = B; site + 4 <= B + text_size; site += 2) {
		uint32_t hw1 = *(uint16_t *)site, hw2 = *(uint16_t *)(site + 2);
		if ((hw1 & 0xf800) != 0xf000 || (hw2 & 0xd001) != 0xc000)
			continue;
		uint32_t to = ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(hw1, hw2);
		if (to < B || to + 12 > B + text_size)
			continue;
		uint32_t slot = plt_stub_slot(to);
		if (slot < lo || slot > hi)
			continue;
		stubs[(slot - lo) / 4] = to;
		if (nsites < 200000)
			sites[nsites++] = site;
	}
	printf("%u call sites to play\n", nsites);
	pthread_t t[4];
	for (int i = 0; i < 4; i++)
		pthread_create(&t[i], NULL, player, (void *)(intptr_t)(i & 1));
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	usleep(300000);
	dc_report();

	/* every changed word must be a site, rewritten as a direct call to its slot's function */
	uint32_t changed = 0, wrong = 0, direct = 0;
	for (uint32_t off = 0; off < text_size; off += 2) {
		if (*(uint16_t *)(mem + off) == *(uint16_t *)(orig + off))
			continue;
		changed++;
	}
	for (uint32_t i = 0; i < nsites; i++) {
		uint32_t site = sites[i];
		uint32_t off = site - B;
		if (!memcmp(mem + off, orig + off, 4))
			continue;
		uint32_t ohw1 = *(uint16_t *)(orig + off), ohw2 = *(uint16_t *)(orig + off + 2);
		uint32_t to = ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(ohw1, ohw2);
		uint32_t idx = (plt_stub_slot(to) - lo) / 4;
		uint32_t hw1 = *(uint16_t *)site, hw2 = *(uint16_t *)(site + 2);
		int blx = (hw2 & 0x1000) == 0;
		uint32_t dst = blx ? ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(hw1, hw2)
		                   : (site + 4 + (uint32_t)thumb_call_offset(hw1, hw2)) | 1;
		if ((hw1 & 0xf800) != 0xf000 || dst != want[idx])
			wrong++;
		direct++;
	}
	printf("halfwords changed %u, sites made direct %u (writes %d), wrong %u, wrong returns %d\n",
	       changed, direct, writes, wrong, bad_returns);
	/* every changed halfword must lie in a site made direct */
	uint32_t stray = 0;
	for (uint32_t off = 0; off < text_size; off += 2) {
		if (*(uint16_t *)(mem + off) == *(uint16_t *)(orig + off))
			continue;
		uint32_t a = B + off, in = 0;
		/* binary search would be faster; the sites are sorted */
		uint32_t l = 0, h = nsites;
		while (l < h) {
			uint32_t mid = (l + h) / 2;
			if (sites[mid] + 4 <= a)
				l = mid + 1;
			else
				h = mid;
		}
		if (l < nsites && sites[l] <= a && a < sites[l] + 4 && memcmp(mem + (sites[l] - B), orig + (sites[l] - B), 4))
			in = 1;
		if (!in)
			stray++;
	}
	printf("halfwords changed outside the sites made direct: %u\n", stray);
	int fail = wrong || bad_returns || stray;
	/* hook one busy slot later: its sites must go back */
	uint32_t busiest = 0, best = 0;
	for (uint32_t idx = 0; idx < nslots; idx++) {
		uint32_t c = 0;
		for (uint32_t i = 0; i < nsites; i++) {
			uint32_t off = sites[i] - B;
			uint32_t ohw1 = *(uint16_t *)(orig + off), ohw2 = *(uint16_t *)(orig + off + 2);
			uint32_t to = ((sites[i] + 4) & ~3u) + (uint32_t)thumb_call_offset(ohw1, ohw2);
			if (to == stubs[idx] && memcmp(mem + off, orig + off, 4))
				c++;
		}
		if (c > best) {
			best = c;
			busiest = idx;
		}
		if (idx > 400)
			break;
	}
	dc_slot_hooked(lo + busiest * 4);
	uint32_t back = 0, still = 0;
	for (uint32_t i = 0; i < nsites; i++) {
		uint32_t off = sites[i] - B;
		uint32_t ohw1 = *(uint16_t *)(orig + off), ohw2 = *(uint16_t *)(orig + off + 2);
		uint32_t to = ((sites[i] + 4) & ~3u) + (uint32_t)thumb_call_offset(ohw1, ohw2);
		if (to != stubs[busiest])
			continue;
		if (memcmp(mem + off, orig + off, 4))
			still++;
		else
			back++;
	}
	printf("slot %u hooked later: %u sites back, %u still direct (of %u)\n", busiest, back, still, best);
	fail |= still != 0;
	FILE *o = fopen(argv[2], "wb");
	uint8_t *outb = malloc(n);
	memcpy(outb, file, n);
	memcpy(outb, mem, text_size);
	fwrite(outb, 1, n, o);
	fclose(o);
	printf(fail ? "FAIL\n" : "ok\n");
	return fail;
}
