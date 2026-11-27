#ifndef JE_BIONIC_H
#define JE_BIONIC_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "so_util.h"

extern const so_override_t bionic_libc_overrides[];     /* bionic_libc.c */
extern const int bionic_libc_override_count;
extern const so_override_t bionic_stdio_overrides[];    /* bionic_stdio.c */
extern const int bionic_stdio_override_count;
extern const so_override_t bionic_pthread_overrides[];  /* bionic_pthread.c */
extern const int bionic_pthread_override_count;
extern const so_override_t android_overrides[];         /* android.c */
extern const int android_override_count;
extern const so_override_t sdl_overrides[];             /* sdl_glue.c */
extern const int sdl_override_count;
extern const so_override_t opensl_overrides[];          /* opensl.c */
extern const int opensl_override_count;

void bionic_libc_init(void);
/* The stdio side: __sF, the current directory and the stdout logger. */
void bionic_stdio_init(void);

void *je_malloc(size_t size);
void *je_calloc(size_t count, size_t size);
void *je_realloc(void *p, size_t size);
void je_free(void *p);
void *je_memalign(size_t alignment, size_t size);
extern uint32_t g_heap_allocs;
extern uint32_t g_heap_frees;

/* mmap is emulated on top of memalign(0x1000) with a table of 1024 slots. */
void *je_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset);
int je_munmap(void *addr, size_t len);

int je_fnmatch(const char *pattern, const char *string, int flags);

/* android.c */
void *je_dlopen(const char *path, int flags);
void *je_dlsym(void *handle, const char *name);

/* bionic_stdio.c */
/* Maps a game path ("/data/...", relative paths, "obb" and so on) to the
 * path on the card (ux0:...); out holds at most `size` bytes. */
void bionic_map_path(const char *path, char *out, int size);
/* How many times the game touched a file that is gone (the game's data
 * folder or OBB vanished); reported by the profiler. */
uint32_t fs_gone_hits(void);

void fs_set_logging(int on);
int fs_open_files(void);

#endif
