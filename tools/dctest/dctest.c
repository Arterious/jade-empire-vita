#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "../../loader/dc_insn.h"

#define B 0x40000000u

int main(int argc, char **argv) {
	if (argc < 3)
		return 2;
	FILE *f = fopen(argv[1], "rb");
	if (!f)
		return 2;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *file = malloc(n);
	if (fread(file, 1, n, f) != (size_t)n)
		return 2;
	fclose(f);
	Elf32_Ehdr *eh = (Elf32_Ehdr *)file;
	Elf32_Phdr *ph = (Elf32_Phdr *)(file + eh->e_phoff);
	uint32_t text_size = 0, data_va = 0, data_off = 0, data_fsz = 0, data_msz = 0;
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
	if (mem != (uint8_t *)B) {
		perror("mmap");
		return 2;
	}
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
	int nrel = jmpsz / sizeof(Elf32_Rel);
	uint32_t lo = 0xffffffff, hi = 0;
	for (int i = 0; i < nrel; i++) {
		uint32_t a = B + jmprel[i].r_offset;
		if (a < lo) lo = a;
		if (a > hi) hi = a;
	}
	uint32_t nslots = (hi - lo) / 4 + 1;
	uint32_t *target = calloc(nslots, 4), *stub = calloc(nslots, 4);
	const char **name = calloc(nslots, sizeof(char *));
	int own = 0;
	for (int i = 0; i < nrel; i++) {
		uint32_t idx = (B + jmprel[i].r_offset - lo) / 4;
		Elf32_Sym *s = &syms[ELF32_R_SYM(jmprel[i].r_info)];
		name[idx] = str + s->st_name;
		if (s->st_shndx != SHN_UNDEF && s->st_value != 0 && (s->st_value & ~1u) < text_size) {
			target[idx] = B + s->st_value;
			own++;
		}
	}
	uint32_t tlo = B, thi = B + text_size, stubs = 0;
	for (uint32_t p = tlo; p + 12 <= thi; p += 4) {
		uint32_t s = plt_stub_slot(p);
		if (s < lo || s > hi || ((s - lo) & 3))
			continue;
		uint32_t next = p + 24 <= thi ? plt_stub_slot(p + 12) : 0;
		uint32_t prev = p >= tlo + 12 ? plt_stub_slot(p - 12) : 0;
		if ((next < lo || next > hi) && (prev < lo || prev > hi))
			continue;
		stub[(s - lo) / 4] = p;
		stubs++;
		p += 8;
	}
	/* stub address -> slot index */
	printf("%d JUMP_SLOTs, %d of the library's own functions, %u stubs\n", nrel, own, stubs);
	uint32_t found = 0, own_sites = 0, bad = 0, rt_bad = 0, arm_targets = 0;
	uint8_t *patched = malloc(n);
	memcpy(patched, file, n);
	/* the stubs, sorted, for a lookup by address */
	for (uint32_t site = tlo; site + 4 <= thi; site += 2) {
		uint32_t hw1 = *(uint16_t *)site, hw2 = *(uint16_t *)(site + 2);
		if ((hw1 & 0xf800) != 0xf000 || (hw2 & 0xd001) != 0xc000)
			continue;
		uint32_t to = ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(hw1, hw2);
		uint32_t pltlo = stub[0] ? stub[0] : 0;
		(void)pltlo;
		/* which slot has this stub */
		if (to < tlo || to >= thi)
			continue;
		uint32_t s = plt_stub_slot(to);
		if (s < lo || s > hi || ((s - lo) & 3))
			continue;
		uint32_t idx = (s - lo) / 4;
		if (stub[idx] != to)
			continue;
		found++;
		uint32_t back;
		if (!original_call(site, to, 1, &back) || back != (hw1 | (hw2 << 16)))
			rt_bad++;
		if (!target[idx])
			continue;
		own_sites++;
		uint32_t insn;
		if (!thumb_call_encode(site, target[idx], &insn)) {
			bad++;
			continue;
		}
		uint32_t n1 = insn & 0xffff, n2 = insn >> 16;
		int blx = (n2 & 0x1000) == 0;
		uint32_t dst = blx ? ((site + 4) & ~3u) + (uint32_t)thumb_call_offset(n1, n2)
		                   : site + 4 + (uint32_t)thumb_call_offset(n1, n2);
		uint32_t want = blx ? target[idx] : (target[idx] & ~1u);
		if (dst != want || blx != !(target[idx] & 1))
			bad++;
		if (blx)
			arm_targets++;
		memcpy(patched + (site - B), &insn, 4);
	}
	printf("Thumb BLX to a stub: %u (round trip of the original wrong: %u), to the library's own functions: %u, "
	       "encoding wrong: %u, of them to ARM functions: %u\n", found, rt_bad, own_sites, bad, arm_targets);
	FILE *o = fopen(argv[2], "wb");
	fwrite(patched, 1, n, o);
	fclose(o);
	return bad || rt_bad;
}
