#ifndef JE_LOG_H
#define JE_LOG_H

#include <stdarg.h>
#include <stdint.h>

void log_init(void);
void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_vprintf(const char *fmt, va_list ap);
void log_flush(void);        /* write out and sync now */

void log_file_append(const char *path, char *text, int len, int truncate);
void log_sync_mode(void);    /* from now on every line goes straight to the card (crash path) */

/* The slowest card write and sync since the last call (microseconds). */
void log_take_slowest(uint32_t *write_us, uint32_t *sync_us);

/* Stages: what the loader is doing, shown on the start-up screen. */
void log_stage(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *log_stage_name(void);
int log_stage_count(void);

/* The last file the game opened, for hang and crash reports; g_io_activity
 * counts file calls so the watchdog can tell a stall from a long load. */
extern volatile uint32_t g_io_activity;
void log_set_last_file(const char *path);
const char *log_last_file(void);

/* Show a message on the screen and stop. */
void log_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

/* File traffic counters, reported every 10 seconds as [io] lines. */
typedef struct {
	uint64_t game_read_bytes;   /* what the game read through its stdio */
	uint64_t game_read_us;
	uint32_t game_read_calls;
	uint32_t pad0;
	uint64_t inflate_bytes;     /* compressed OBB entries unpacked */
	uint64_t inflate_us;
	uint32_t inflate_calls;
	uint32_t pad1;
	uint64_t card_bytes;        /* what actually came off the card */
	uint64_t card_us;
	uint32_t card_reads;
	uint32_t card_seeks;
	uint32_t obb_hits;          /* OBB cache */
	uint32_t obb_blocks;
	uint32_t obb_direct;
	uint32_t card_slowest_us;
	uint32_t obb_waits;         /* waited for a block another thread was loading */
	uint32_t deflate_calls;     /* compression (saves) */
	uint64_t deflate_in;        /* bytes the game gave deflate */
	uint64_t deflate_us;        /* estimated: every 16th call is timed */
} io_stats_t;

extern io_stats_t g_io;
void io_report(void);

#endif
