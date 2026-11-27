#include <pthread.h>
#include <stdint.h>
typedef struct { pthread_mutex_t m; } plat_mutex_t;
static inline int plat_mutex_init(plat_mutex_t *m, const char *n) { (void)n; return pthread_mutex_init(&m->m, NULL); }
static inline void plat_mutex_lock(plat_mutex_t *m) { pthread_mutex_lock(&m->m); }
static inline void plat_mutex_unlock(plat_mutex_t *m) { pthread_mutex_unlock(&m->m); }
int plat_thread_id(void);
void plat_sleep_us(uint32_t us);
int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int hp);
