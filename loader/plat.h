#ifndef JE_PLAT_H
#define JE_PLAT_H

#include <stddef.h>
#include <stdint.h>
#include <psp2/kernel/threadmgr.h>

/* ---- files ---- */
int plat_open_append(const char *path);          /* create and append; -1 on error */
int plat_write(int fd, const void *buf, uint32_t len);
void plat_sync(int fd);
int plat_mkdir(const char *path);
void plat_truncate(const char *path);            /* create or empty a file */
int plat_rename_over(const char *from, const char *to);   /* 1 when renamed */
int plat_exists(const char *path);
void plat_delete_file(const char *path);
int64_t plat_file_size(const char *path);        /* -1 when it does not exist */
/* The whole file in a malloc'ed buffer with a zero byte behind it; NULL on error. */
void *plat_read_file(const char *path, uint32_t *size);
int plat_write_file(const char *path, const void *buf, uint32_t len);   /* 0 ok, -1 error */

int plat_trial_found(const char *path);
int plat_trial_begin(const char *path);           /* 0 ok */

/* ---- locks and threads ---- */
typedef struct {
	SceKernelLwMutexWork work;
	int ok;                                      /* the mutex was created */
} plat_mutex_t;

int plat_mutex_init(plat_mutex_t *m, const char *name);   /* 0 ok, -1 error */
void plat_mutex_lock(plat_mutex_t *m);           /* no-ops when the mutex does not exist */
void plat_mutex_unlock(plat_mutex_t *m);
/* A wake-up signal for a helper thread (a semaphore with at most one
 * pending signal): signal from any thread, wait with a timeout. */
typedef struct {
	int id;                                      /* 0: not created */
} plat_signal_t;
int plat_signal_init(plat_signal_t *s, const char *name);  /* 0 ok, -1 error */
void plat_signal_raise(plat_signal_t *s);
void plat_signal_wait(plat_signal_t *s, uint32_t timeout_us);
/* Starts a thread through the watchdog's naming; high_prio picks the user
 * highest priority instead of the default. 0 ok, -1 error. */
int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio);

int plat_pthread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio);
void plat_sleep_us(uint32_t us);
uint64_t plat_time_us(void);
int plat_thread_id(void);

/* ---- memory ---- */
/* A kubridge memory block (RX when exec); at `addr` when non-zero. Logs a
 * "[mem]" line and returns NULL when refused; *uid receives the block id. */
void *plat_alloc_block(const char *name, uintptr_t addr, uint32_t size, int exec, int *uid);
/* Code and read-only data are written through kubridge, in 64 KB steps. */
void plat_text_write(void *dst, const void *src, uint32_t len);
void plat_flush_caches(const void *p, uint32_t len);
void plat_mem_report(const char *tag);           /* "[mem] ..." line: system and newlib heap */

/* ---- system ---- */
int plat_system_language(void);                  /* SCE_SYSTEM_PARAM_LANG_*, -1 when unknown */
int plat_select_seen(void);                      /* 1 once SELECT was pressed at start-up */
int plat_select_done(void);                      /* stops watching SELECT and hides the hint */

/* ---- debugging ---- */
void plat_debug_print(const char *line);         /* to the system debug output */
int plat_combo_pressed(void);                    /* L + R + d-pad down, once per press */

/* ---- the start-up screen (text, until the game takes over the display) ---- */
void screen_progress(unsigned stage);
void screen_off(void);                           /* no more output */
void screen_line(const char *text);
void screen_stage(const char *text);             /* grey, indented */
void screen_status(const char *text);            /* rewrites the current line */
void screen_fatal(const char *message) __attribute__((noreturn));   /* until START */
/* d-pad menu: the index chosen, or -1 when backed out */
int screen_menu(const char *title, const char *const *items, int count, int selected);

/* ---- audio ports ---- */
int plat_audio_grain(void);                      /* samples per output call */
/* A BGM port at `rate` when the system takes it, else a MAIN port at 48000;
 * *actual_rate receives the rate in use. Returns the port. */
int plat_audio_open(int rate, int *actual_rate);
int plat_audio_output(int port, const void *samples);
void plat_audio_volume(int port, float volume);  /* 0..1, both channels */
void plat_audio_close(int port);

#endif
