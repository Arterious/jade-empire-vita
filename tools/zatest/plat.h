#ifndef PLAT_H
#define PLAT_H
#include <stdint.h>
#include <pthread.h>
#include <semaphore.h>
typedef struct { pthread_mutex_t m; int ok; } plat_mutex_t;
typedef struct { sem_t s; int id; } plat_signal_t;
int plat_mutex_init(plat_mutex_t *m, const char *name);
void plat_mutex_lock(plat_mutex_t *m);
void plat_mutex_unlock(plat_mutex_t *m);
int plat_signal_init(plat_signal_t *s, const char *name);
void plat_signal_raise(plat_signal_t *s);
void plat_signal_wait(plat_signal_t *s, uint32_t timeout_us);
int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio);
uint64_t plat_time_us(void);
int plat_thread_id(void);
void plat_sleep_us(uint32_t us);
#endif
