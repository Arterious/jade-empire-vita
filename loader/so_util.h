#ifndef JE_SO_UTIL_H
#define JE_SO_UTIL_H

#include <stddef.h>
#include <stdint.h>

typedef struct so_module {
	struct so_module *next;     /* loaded modules form a list in load order */
	char name[64];              /* file name without the folder */
	int text_blk;               /* kubridge memory block ids */
	int data_blk;
	uintptr_t base;             /* load address; ELF virtual addresses are relative to it */
	uintptr_t text_base;        /* the executable segment (written only through kubridge) */
	uint32_t text_size;
	uintptr_t data_base;        /* the writable segment, page aligned; 0 when there is none */
	uint32_t data_size;
	void *dynamic;              /* the dynamic section */
	void *symtab;               /* Elf32_Sym[] */
	uint32_t num_syms;          /* from the ELF hash table */
	const char *strtab;
	uint32_t *hash;
	void *rel;                  /* DT_REL: Elf32_Rel[] */
	int num_rel;
	void *plt_rel;              /* DT_JMPREL: Elf32_Rel[] */
	int num_plt_rel;
	void **init_array;
	int num_init;
	void (*init)(void);
	void *exidx;                /* PT_ARM_EXIDX, for the unwinder */
	int num_exidx;
	uintptr_t relro_start;      /* PT_GNU_RELRO range, recorded but not applied */
	uintptr_t relro_end;
	const char *soname;         /* DT_SONAME, or the file name */
	int num_unresolved;         /* imports so_link could not resolve */
} so_module_t;

/* One import the loader replaces: the symbol name and our function. */
typedef struct {
	const char *name;
	void *fn;
} so_override_t;

/* Joins the override tables into one sorted table (warns about duplicates).
 * The table is copied. */
void so_set_overrides(const so_override_t *table, size_t count);
void *so_find_override(const char *name);

/* Unresolved imports point at a small thunk that logs the call and returns 0. */
void *so_unresolved_thunk(const char *name);

/* 0 when loaded; -1 cannot read, -2 not a 32-bit ARM ELF, -3 bad segments,
 * -4 memory block refused, -5 incomplete dynamic section. */
int so_load(so_module_t *m, const char *path, uintptr_t addr);
/* Returns the module's number of unresolved imports. */
int so_link(so_module_t *m);
void so_run_ctors(so_module_t *m);

void *so_symbol(so_module_t *m, const char *name);
void *so_symbol_any(const char *name);          /* first match in any module */
so_module_t *so_first(void);
/* The module whose text or data holds addr; takes a pointer or an integer. */
so_module_t *so_find_by_addr_u(uintptr_t addr);
#define so_find_by_addr(addr) so_find_by_addr_u((uintptr_t)(addr))
/* The unwind table covering a text address (dl_unwind_find_exidx). */
void *so_find_exidx_u(uintptr_t addr, int *count);
#define so_find_exidx(addr, count) so_find_exidx_u((uintptr_t)(addr), (count))

/* Redirects every GOT/PLT slot that imports `name`; returns how many. */
int so_patch_import(so_module_t *m, const char *name, void *fn);
/* Redirects the ABS32 data words (vtables, function tables) that still point
 * at the module's own definition of `name`; returns how many. */
int so_patch_pointers(so_module_t *m, const char *name, void *fn);

typedef uintptr_t (*so_redirect_fn)(void *ctx, uint32_t sym, const char *name, uintptr_t addr, uintptr_t cur,
                                    int kind);
int so_redirect(so_module_t *m, so_redirect_fn fn, void *ctx);
/* Overwrites a function's first bytes with a jump to `dst` (unused in 0.1.20). */
void so_hook_function(uintptr_t addr, void *dst);

#endif
