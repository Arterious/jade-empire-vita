#ifndef SO_UTIL_H
#define SO_UTIL_H
typedef struct { int dummy; } so_module_t;
void *so_symbol(so_module_t *m, const char *name);
int so_patch_import(so_module_t *m, const char *name, void *fn);
int so_patch_pointers(so_module_t *m, const char *name, void *fn);
#endif
