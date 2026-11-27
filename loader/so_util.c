/* The ELF loader for the game's Android libraries. */
#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "directcall.h"
#include "log.h"
#include "plat.h"
#include "so_util.h"

#define PAGE_SIZE   0x1000u
#define PAGE_MASK   (~(PAGE_SIZE - 1))

#ifndef PT_ARM_EXIDX
#define PT_ARM_EXIDX 0x70000001
#endif
#ifndef R_ARM_ABS32
#define R_ARM_ABS32      2
#define R_ARM_GLOB_DAT   21
#define R_ARM_JUMP_SLOT  22
#define R_ARM_RELATIVE   23
#endif

#define STUB_THUNK_SIZE  16
#define STUB_AREA_SIZE   0x10000

static so_module_t *module_head;
static so_module_t *module_tail;

/* The override table, sorted by name. */
static so_override_t *overrides;
static size_t num_overrides;

/* Unresolved import thunks: one block, handed out 16 bytes at a time. */
static void *thunk_area;
static uint32_t thunk_used;
static int thunk_blk;

/* What unresolved data imports point at: something harmless to read. */
static uint8_t dummy_data[256] __attribute__((aligned(8)));

static int override_cmp(const void *a, const void *b) {
	return strcmp(((const so_override_t *)a)->name, ((const so_override_t *)b)->name);
}

void so_set_overrides(const so_override_t *table, size_t count) {
	overrides = malloc(count * sizeof(so_override_t));
	memcpy(overrides, table, count * sizeof(so_override_t));
	qsort(overrides, count, sizeof(so_override_t), override_cmp);
	num_overrides = count;
	for (size_t i = 1; i < count; i++)
		if (strcmp(overrides[i - 1].name, overrides[i].name) == 0)
			log_printf("[so] warning: override '%s' listed twice", overrides[i].name);
}

void *so_find_override(const char *name) {
	int lo = 0, hi = (int)num_overrides - 1;
	while (lo <= hi) {
		int mid = (lo + hi) >> 1;
		int c = strcmp(name, overrides[mid].name);
		if (c == 0)
			return overrides[mid].fn;
		if (c < 0)
			hi = mid - 1;
		else
			lo = mid + 1;
	}
	return NULL;
}

/* What an unresolved import calls: the thunk puts the import's name in r0. */
static int unresolved_call(const char *name) {
	log_printf("[so] call to UNRESOLVED import %s (LR=%p) -> returning 0", name, __builtin_return_address(0));
	return 0;
}

void *so_unresolved_thunk(const char *name) {
	if (!thunk_area) {
		thunk_area = plat_alloc_block("so_thunks", STUB_THUNKS_ADDR, STUB_AREA_SIZE, 1, &thunk_blk);
		if (!thunk_area)
			thunk_area = plat_alloc_block("so_thunks", 0, STUB_AREA_SIZE, 1, &thunk_blk);
		if (!thunk_area)
			return NULL;
	}
	if (thunk_used > STUB_AREA_SIZE - STUB_THUNK_SIZE)
		return NULL;

	/* ldr r0, [pc]; ldr pc, [pc]; <name>; <handler> */
	uint32_t thunk[4] = {
		0xe59f0000,
		0xe59ff000,
		(uint32_t)strdup(name),
		(uint32_t)unresolved_call,
	};
	uint8_t *dst = (uint8_t *)thunk_area + thunk_used;
	plat_text_write(dst, thunk, STUB_THUNK_SIZE);
	plat_flush_caches(dst, STUB_THUNK_SIZE);
	thunk_used += STUB_THUNK_SIZE;
	return dst;
}

int so_load(so_module_t *m, const char *path, uintptr_t addr) {
	memset(m, 0, sizeof(*m));
	const char *slash = strrchr(path, '/');
	snprintf(m->name, sizeof(m->name), "%s", slash ? slash + 1 : path);

	uint32_t file_size = 0;
	uint8_t *file = plat_read_file(path, &file_size);
	if (!file) {
		log_printf("[so] cannot read %s", path);
		return -1;
	}
	const Elf32_Ehdr *eh = (const Elf32_Ehdr *)file;
	if (file_size < sizeof(Elf32_Ehdr) || memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
	    eh->e_ident[EI_CLASS] != ELFCLASS32 || eh->e_machine != EM_ARM) {
		log_printf("[so] %s is not a 32-bit ARM ELF", path);
		free(file);
		return -2;
	}

	/* Find the text segment (the first executable PT_LOAD), the one data
	 * segment, the dynamic section, the unwind table and the RELRO range. */
	const Elf32_Phdr *text = NULL, *data = NULL, *dyn = NULL, *exidx = NULL, *relro = NULL;
	const Elf32_Phdr *ph = (const Elf32_Phdr *)(file + eh->e_phoff);
	for (unsigned i = 0; i < eh->e_phnum; i++, ph++) {
		if (ph->p_type == PT_LOAD) {
			if (ph->p_flags & PF_X) {
				if (!text)
					text = ph;
			} else {
				if (data) {
					log_printf("[so] %s: more than two PT_LOAD segments", path);
					free(file);
					return -3;
				}
				data = ph;
			}
		} else if (ph->p_type == PT_DYNAMIC) {
			dyn = ph;
		} else if (ph->p_type == PT_ARM_EXIDX) {
			exidx = ph;
		} else if (ph->p_type == PT_GNU_RELRO) {
			relro = ph;
		}
	}
	if (!dyn || !text) {
		log_printf("[so] %s: missing text or dynamic segment", path);
		free(file);
		return -3;
	}
	if (text->p_vaddr >= PAGE_SIZE) {
		log_printf("[so] %s: text does not start at 0", path);
		free(file);
		return -3;
	}

	/* The text block covers every page up to the end of the text segment;
	 * it is filled through kubridge because it is mapped read-only. */
	uint32_t text_size = (text->p_vaddr + text->p_memsz + PAGE_SIZE - 1) & PAGE_MASK;
	uint8_t *block = plat_alloc_block(m->name, addr, text_size, 1, &m->text_blk);
	if (!block) {
		log_printf("[so] %s: text alloc (%u bytes @0x%08x) failed", path, text_size, (unsigned)addr);
		free(file);
		return -4;
	}
	m->base = m->text_base = (uintptr_t)block;
	m->text_size = text_size;
	uint8_t *image = calloc(1, text_size);
	memcpy(image + text->p_vaddr, file + text->p_offset, text->p_filesz);
	plat_text_write(block, image, text_size);
	free(image);

	if (data) {
		uint32_t start = data->p_vaddr & PAGE_MASK;
		if (start < text_size) {
			log_printf("[so] %s: data overlaps text page", path);
			free(file);
			return -3;
		}
		uint32_t len = ((data->p_vaddr + data->p_memsz + PAGE_SIZE - 1) & PAGE_MASK) - start;
		void *want = block + start;
		void *got = plat_alloc_block(m->name, (uintptr_t)want, len, 0, &m->data_blk);
		if (!got || got != want) {
			log_printf("[so] %s: data alloc @0x%08x failed (%p)", path, (unsigned)(uintptr_t)want, got);
			free(file);
			return -4;
		}
		memset(got, 0, len);
		memcpy(block + data->p_vaddr, file + data->p_offset, data->p_filesz);
		m->data_size = len;
		m->data_base = (uintptr_t)want;
	}
	free(file);

	/* The dynamic section, now in memory. */
	const Elf32_Dyn *d = (const Elf32_Dyn *)(m->base + dyn->p_vaddr);
	m->dynamic = (void *)d;
	uint32_t pltrelsz = 0, relsz = 0, init_arraysz = 0, soname_off = 0;
	int have_soname = 0;
	for (; d->d_tag != DT_NULL; d++) {
		switch (d->d_tag) {
		case DT_PLTRELSZ:     pltrelsz = d->d_un.d_val; break;
		case DT_HASH:         m->hash = (uint32_t *)(d->d_un.d_ptr + m->base); break;
		case DT_STRTAB:       m->strtab = (const char *)(d->d_un.d_ptr + m->base); break;
		case DT_SYMTAB:       m->symtab = (void *)(d->d_un.d_ptr + m->base); break;
		case DT_INIT:         m->init = (void (*)(void))(d->d_un.d_ptr + m->base); break;
		case DT_SONAME:       soname_off = d->d_un.d_val; have_soname = 1; break;
		case DT_REL:          m->rel = (void *)(d->d_un.d_ptr + m->base); break;
		case DT_RELSZ:        relsz = d->d_un.d_val; break;
		case DT_JMPREL:       m->plt_rel = (void *)(d->d_un.d_ptr + m->base); break;
		case DT_INIT_ARRAY:   m->init_array = (void **)(d->d_un.d_ptr + m->base); break;
		case DT_INIT_ARRAYSZ: init_arraysz = d->d_un.d_val; break;
		}
	}
	if (!m->symtab || !m->strtab || !m->hash) {
		log_printf("[so] %s: incomplete dynamic section", path);
		return -5;
	}
	m->num_syms = m->hash[1];
	m->num_rel = relsz / sizeof(Elf32_Rel);
	m->num_plt_rel = pltrelsz / sizeof(Elf32_Rel);
	m->num_init = init_arraysz / sizeof(void *);
	m->soname = have_soname ? m->strtab + soname_off : m->name;
	if (exidx && exidx->p_memsz) {
		m->num_exidx = exidx->p_memsz / sizeof(Elf32_Rel);   /* 8 bytes per entry */
		m->exidx = (void *)(exidx->p_vaddr + m->base);
	}
	if (relro && relro->p_memsz) {
		m->relro_start = relro->p_vaddr + m->base;
		m->relro_end = relro->p_vaddr + relro->p_memsz + m->base;
	}

	/* Append to the list of loaded modules. */
	if (module_head)
		module_tail->next = m;
	else
		module_head = m;
	module_tail = m;

	log_printf("[so] loaded %s at 0x%08x (text 0x%x, data 0x%08x+0x%x, %d syms, %d+%d relocs, %d ctors)",
	           m->soname, (unsigned)m->base, m->text_size, (unsigned)m->data_base, m->data_size,
	           m->num_syms, m->num_rel, m->num_plt_rel, m->num_init);
	return 0;
}

/* ELF hash lookup in one module. */
void *so_symbol(so_module_t *m, const char *name) {
	const uint32_t *hash = m->hash;
	uint32_t nbucket = hash[0];
	const uint32_t *bucket = hash + 2;
	const uint32_t *chain = bucket + nbucket;
	const Elf32_Sym *syms = m->symtab;

	uint32_t h = 0;
	for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
		h = (h << 4) + *p;
		uint32_t g = h & 0xf0000000;
		if (g)
			h ^= g >> 24;
		h &= ~g;
	}
	for (uint32_t i = bucket[h % nbucket]; i; i = chain[i]) {
		const Elf32_Sym *s = &syms[i];
		if (s->st_shndx != 0 && strcmp(m->strtab + s->st_name, name) == 0)
			return (void *)(m->base + s->st_value);
	}
	return NULL;
}

void *so_symbol_any(const char *name) {
	for (so_module_t *m = module_head; m; m = m->next) {
		void *p = so_symbol(m, name);
		if (p)
			return p;
	}
	return NULL;
}

so_module_t *so_first(void) {
	return module_head;
}

so_module_t *so_find_by_addr_u(uintptr_t addr) {
	for (so_module_t *m = module_head; m; m = m->next) {
		if (addr >= m->text_base && addr < m->text_base + m->text_size)
			return m;
		if (m->data_size && addr >= m->data_base && addr < m->data_base + m->data_size)
			return m;
	}
	return NULL;
}

static const Elf32_Rel *reloc_at(const so_module_t *m, int i) {
	if (i < m->num_rel)
		return (const Elf32_Rel *)m->rel + i;
	return (const Elf32_Rel *)m->plt_rel + (i - m->num_rel);
}

static int in_text(const so_module_t *m, uintptr_t addr) {
	return addr >= m->text_base && addr < m->text_base + m->text_size;
}

/* A word in the image: the text segment is read-only for us. */
static void write_word(const so_module_t *m, uintptr_t addr, uint32_t value) {
	if (in_text(m, addr))
		plat_text_write((void *)addr, &value, 4);
	else
		*(uint32_t *)addr = value;
}

int so_link(so_module_t *m) {
	const Elf32_Sym *syms = m->symtab;
	/* Each symbol is resolved once: its value, and 1 = found elsewhere,
	 * 2 = unresolved (thunk or dummy). */
	uint32_t *cache = calloc(m->num_syms, 4);
	uint8_t *state = calloc(m->num_syms, 1);
	int total = m->num_rel + m->num_plt_rel;

	for (int i = 0; i < total; i++) {
		const Elf32_Rel *r = reloc_at(m, i);
		uint32_t offset = r->r_offset;
		uint32_t type = ELF32_R_TYPE(r->r_info);
		uint32_t sym = ELF32_R_SYM(r->r_info);
		uintptr_t where = m->base + offset;

		if (type == R_ARM_RELATIVE) {
			write_word(m, where, *(uint32_t *)where + m->base);
			continue;
		}
		if (type == 0)
			continue;
		if (type != R_ARM_ABS32 && type != R_ARM_GLOB_DAT && type != R_ARM_JUMP_SLOT) {
			log_printf("[so] %s: unsupported relocation type %d at 0x%x", m->name, type, offset);
			continue;
		}

		uint32_t value = 0;
		if (sym != 0) {
			const Elf32_Sym *s = &syms[sym];
			if (s->st_shndx != 0) {
				value = m->base + s->st_value;
			} else if (state[sym]) {
				value = cache[sym];
			} else {
				const char *name = m->strtab + s->st_name;
				uint32_t found = (uint32_t)(uintptr_t)so_find_override(name);
				if (!found) {
					for (so_module_t *o = module_head; o; o = o->next) {
						if (o == m)
							continue;
						found = (uint32_t)(uintptr_t)so_symbol(o, name);
						if (found)
							break;
					}
				}
				if (found) {
					cache[sym] = found;
					state[sym] = 1;
					value = found;
				} else if (ELF32_ST_BIND(s->st_info) == STB_WEAK) {
					/* weak imports may stay 0 */
					cache[sym] = 0;
					state[sym] = 2;
					value = 0;
				} else {
					const char *kind;
					if (type == R_ARM_JUMP_SLOT || ELF32_ST_TYPE(s->st_info) == STT_FUNC) {
						cache[sym] = (uint32_t)(uintptr_t)so_unresolved_thunk(name);
						kind = "function";
					} else {
						cache[sym] = (uint32_t)(uintptr_t)dummy_data;
						kind = "data";
					}
					state[sym] = 2;
					m->num_unresolved++;
					log_printf("[so] %s: UNRESOLVED %s %s", m->name, kind, name);
					value = cache[sym];
				}
			}
		}
		if (type == R_ARM_ABS32)
			value += *(uint32_t *)where;      /* the addend is in place */
		write_word(m, where, value);
	}

	free(cache);
	free(state);
	plat_flush_caches((void *)m->text_base, m->text_size);
	log_printf("[so] linked %s (%d unresolved)", m->soname, m->num_unresolved);
	return m->num_unresolved;
}

void so_run_ctors(so_module_t *m) {
	log_printf("[so] running %d constructors of %s", m->num_init, m->soname);
	if (m->init)
		m->init();
	for (int i = 0; i < m->num_init; i++) {
		uintptr_t fn = (uintptr_t)m->init_array[i];
		if (fn != 0 && fn != (uintptr_t)-1)
			((void (*)(void))fn)();
	}
	log_printf("[so] constructors of %s done", m->soname);
}

int so_patch_import(so_module_t *m, const char *name, void *fn) {
	int count = 0;
	int total = m->num_rel + m->num_plt_rel;
	for (int i = 0; i < total; i++) {
		const Elf32_Rel *r = reloc_at(m, i);
		uint32_t type = ELF32_R_TYPE(r->r_info);
		if (type != R_ARM_GLOB_DAT && type != R_ARM_JUMP_SLOT)
			continue;
		const Elf32_Sym *s = (const Elf32_Sym *)m->symtab + ELF32_R_SYM(r->r_info);
		if (strcmp(m->strtab + s->st_name, name) != 0)
			continue;
		if (type == R_ARM_JUMP_SLOT)
			dc_slot_hooked(m->base + r->r_offset);   /* direct call sites go back to the slot */
		write_word(m, m->base + r->r_offset, (uint32_t)(uintptr_t)fn);
		count++;
	}
	return count;
}

int so_patch_pointers(so_module_t *m, const char *name, void *fn) {
	int count = 0;
	for (int i = 0; i < m->num_rel; i++) {
		const Elf32_Rel *r = (const Elf32_Rel *)m->rel + i;
		if (ELF32_R_TYPE(r->r_info) != R_ARM_ABS32)
			continue;
		const Elf32_Sym *s = (const Elf32_Sym *)m->symtab + ELF32_R_SYM(r->r_info);
		if (s->st_value == 0 || strcmp(m->strtab + s->st_name, name) != 0)
			continue;
		uintptr_t where = m->base + r->r_offset;
		if (*(uint32_t *)where == m->base + s->st_value) {
			write_word(m, where, (uint32_t)(uintptr_t)fn);
			count++;
		}
	}
	return count;
}

int so_redirect(so_module_t *m, so_redirect_fn fn, void *ctx) {
	int count = 0;
	int total = m->num_rel + m->num_plt_rel;
	for (int i = 0; i < total; i++) {
		const Elf32_Rel *r = reloc_at(m, i);
		uint32_t type = ELF32_R_TYPE(r->r_info);
		int kind;
		if (type == R_ARM_GLOB_DAT || type == R_ARM_JUMP_SLOT)
			kind = 0;
		else if (type == R_ARM_ABS32)
			kind = 1;
		else
			continue;
		uint32_t sym = ELF32_R_SYM(r->r_info);
		if (sym == 0)
			continue;
		const Elf32_Sym *s = (const Elf32_Sym *)m->symtab + sym;
		if (s->st_shndx == 0 || s->st_value == 0)
			continue;                       /* not defined here */
		uintptr_t where = m->base + r->r_offset;
		uintptr_t cur = *(uint32_t *)where;
		uintptr_t to = fn(ctx, sym, m->strtab + s->st_name, m->base + s->st_value, cur, kind);
		if (to == 0 || to == cur)
			continue;
		if (type == R_ARM_JUMP_SLOT)
			dc_slot_hooked(where);
		write_word(m, where, (uint32_t)to);
		count++;
	}
	return count;
}

void so_hook_function(uintptr_t addr, void *dst) {
	if (!addr)
		return;
	uint32_t code[4];
	if (addr & 1) {
		/* Thumb: ldr.w pc, [pc] with the target right behind it; a nop first
		 * when the code is not word aligned. */
		uintptr_t p = addr & ~(uintptr_t)1;
		if (addr & 2) {
			uint16_t nop = 0xbf00;
			plat_text_write((void *)p, &nop, 2);
			p += 2;
		}
		code[0] = 0xf000f8df;
		code[1] = (uint32_t)(uintptr_t)dst;
		plat_text_write((void *)p, code, 8);
		plat_flush_caches((void *)p, 16);
	} else {
		/* ARM: ldr pc, [pc, #-4] */
		code[0] = 0xe51ff004;
		code[1] = (uint32_t)(uintptr_t)dst;
		plat_text_write((void *)addr, code, 8);
		plat_flush_caches((void *)addr, 8);
	}
}

void *so_find_exidx_u(uintptr_t addr, int *count) {
	for (so_module_t *m = module_head; m; m = m->next) {
		if (addr >= m->text_base && addr < m->text_base + m->text_size) {
			if (count)
				*count = m->num_exidx;
			return m->exidx;
		}
	}
	if (count)
		*count = 0;
	return NULL;
}
