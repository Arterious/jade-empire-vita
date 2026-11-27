#ifndef JE_HEAP_H
#define JE_HEAP_H

#include <stddef.h>
#include <stdint.h>

/* Large heap blocks (16 KB and up) are tracked with the game code that
 * asked for them, for [heap] reports when memory runs short. */
void memtrack_add(void *p, size_t n, void *caller);
size_t memtrack_take(void *p, void **caller);   /* 0 when not tracked */
void memtrack_remove(void *p);
void heap_mark(void *p, uint32_t flags);        /* HEAP_TEXTURE_SOURCE, HEAP_BUFFER_SOURCE */
#define HEAP_TEXTURE_SOURCE 1
#define HEAP_BUFFER_SOURCE  2
void heap_report(const char *tag, int force);
/* libc++'s operator new imports record their callers too. */
void heap_hook_new(void);
void *heap_retry_malloc(size_t size);

void heap_cache_init(void);                     /* settings; after prof knows the game thread */
void *heap_cache_get(size_t n);                 /* NULL: allocate as usual */
int heap_cache_put(void *p, size_t usable);     /* 1: kept (do not free) */
void heap_cache_stats(uint32_t *hits, uint32_t *kept);

#endif
