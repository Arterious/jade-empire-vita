#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <psp2/kernel/clib.h>

#include "config.h"
#include "log.h"
#include "plat.h"
#include "replace.h"
#include "zahead.h"

#define LOG_BUF_SIZE 0x20000

static plat_mutex_t io_mutex;     /* one writer to the card at a time */
static plat_mutex_t buf_mutex;    /* protects the fill buffer */
static char buf_a[LOG_BUF_SIZE], buf_b[LOG_BUF_SIZE];
static char *fill_buf = buf_b, *write_buf = buf_a;
static int fill_len;
static int log_fd = -1;
static int unsynced;
static uint32_t slowest_write_us, slowest_sync_us;
static uint64_t last_sync;
static int direct_mode;           /* crash path: write every line straight away */
static int async_ok;              /* both mutexes and the thread exist */

static char stage_name[160] = "startup";
static int stage_count;

static char last_file[256];
volatile uint32_t g_io_activity;

io_stats_t g_io;
static io_stats_t io_prev;
static uint64_t io_last_report;

static int log_open(void) {
	if (log_fd == -1)
		log_fd = plat_open_append(LOG_PATH);
	return log_fd;
}

/* Swap buffers and write out what was collected. */
static void log_write_out(int force_sync) {
	plat_mutex_lock(&io_mutex);
	plat_mutex_lock(&buf_mutex);
	int len = fill_len;
	char *out = fill_buf;
	fill_buf = write_buf;
	write_buf = out;
	fill_len = 0;
	plat_mutex_unlock(&buf_mutex);

	uint64_t t0 = plat_time_us(), t1 = t0;
	if (len > 0) {
		if (log_open() != -1)
			plat_write(log_fd, out, len);
		unsynced += len;
		t1 = plat_time_us();
		if ((uint32_t)(t1 - t0) > slowest_write_us)
			slowest_write_us = (uint32_t)(t1 - t0);
	}
	if (unsynced && (force_sync || t1 - last_sync >= 5000000)) {
		plat_sync(log_fd);
		uint64_t t2 = plat_time_us();
		if ((uint32_t)(t2 - t1) > slowest_sync_us)
			slowest_sync_us = (uint32_t)(t2 - t1);
		unsynced = 0;
		t1 = t2;
	}
	last_sync = t1;
	plat_mutex_unlock(&io_mutex);
}

/* Text for other files (shaders.txt): queued by any thread and written by
 * je_logflush, so a slow card never holds up the game thread. */
#define FILE_JOBS 32
typedef struct {
	const char *path;   /* a string that stays */
	char *text;         /* malloc'ed, freed once written */
	int len;
	int truncate;       /* empty the file first */
} file_job_t;
static file_job_t file_jobs[FILE_JOBS];
static int file_job_count;

static void file_job_write(file_job_t *j) {
	FILE *f = fopen(j->path, j->truncate ? "w" : "a");
	if (f != NULL) {
		fwrite(j->text, 1, j->len, f);
		fclose(f);
	}
	free(j->text);
}

void log_file_append(const char *path, char *text, int len, int truncate) {
	file_job_t job = { path, text, len, truncate };
	if (async_ok && !direct_mode) {
		plat_mutex_lock(&buf_mutex);
		if (file_job_count < FILE_JOBS) {
			file_jobs[file_job_count++] = job;
			plat_mutex_unlock(&buf_mutex);
			return;
		}
		plat_mutex_unlock(&buf_mutex);
	}
	/* no thread, or the queue is full: write it now */
	plat_mutex_lock(&io_mutex);
	file_job_write(&job);
	plat_mutex_unlock(&io_mutex);
}

static void file_jobs_write_out(void) {
	file_job_t jobs[FILE_JOBS];
	plat_mutex_lock(&buf_mutex);
	int n = file_job_count;
	memcpy(jobs, file_jobs, sizeof(file_job_t) * n);
	file_job_count = 0;
	plat_mutex_unlock(&buf_mutex);
	if (n == 0)
		return;
	plat_mutex_lock(&io_mutex);
	for (int i = 0; i < n; i++)
		file_job_write(&jobs[i]);
	plat_mutex_unlock(&io_mutex);
}

static void log_thread(void *arg) {
	(void)arg;
	for (;;) {
		plat_sleep_us(500000);
		if (!direct_mode) {
			log_write_out(0);
			file_jobs_write_out();
		}
	}
}

void log_init(void) {
	plat_mkdir("ux0:data");
	plat_mkdir(DATA_PATH);
	if (je_recover_file(LOG_PREV_PATH) == 0 && plat_exists(LOG_PATH))
		plat_rename_over(LOG_PATH, LOG_PREV_PATH);
	plat_truncate(LOG_PATH);
	if (plat_mutex_init(&buf_mutex, "je_log") == 0)
		async_ok = plat_mutex_init(&io_mutex, "je_logio") == 0;
	else
		async_ok = 0;
	plat_thread_start("je_logflush", log_thread, NULL, 0x4000, 0);
	log_printf("=== Jade Empire Vita loader " JE_VERSION " (built " __DATE__ " " __TIME__ ") ===");
}

void log_vprintf(const char *fmt, va_list ap) {
	char line[0x600];
	uint64_t t = plat_time_us();
	int n = snprintf(line, sizeof(line), "[%4u.%03u] ", (unsigned)(t / 1000000), (unsigned)(t / 1000 % 1000));
	int m = vsnprintf(line + n, sizeof(line) - 2 - n, fmt, ap);
	if (m >= 0)
		n += m;
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n] = '\n';
	line[n + 1] = 0;
	plat_debug_print(line);
	n++;

	if (!direct_mode && async_ok) {
		for (;;) {
			plat_mutex_lock(&buf_mutex);
			if (fill_len + n <= LOG_BUF_SIZE)
				break;
			plat_mutex_unlock(&buf_mutex);
			log_write_out(0);
		}
		memcpy(fill_buf + fill_len, line, n);
		fill_len += n;
		plat_mutex_unlock(&buf_mutex);
		return;
	}
	if (log_open() != -1)
		plat_write(log_fd, line, n);
}

void log_printf(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	log_vprintf(fmt, ap);
	va_end(ap);
}

void log_flush(void) {
	if (!direct_mode && async_ok) {
		log_write_out(1);
		file_jobs_write_out();
		return;
	}
	if (fill_len > 0) {
		if (log_open() == -1) {
			fill_len = 0;
			return;
		}
		plat_write(log_fd, fill_buf, fill_len);
		fill_len = 0;
	} else if (log_fd == -1) {
		return;
	}
	plat_sync(log_fd);
}

void log_sync_mode(void) {
	direct_mode = 1;
	if (fill_len <= 0)
		return;
	if (log_open() == -1) {
		fill_len = 0;
		return;
	}
	plat_write(log_fd, fill_buf, fill_len);
	fill_len = 0;
}

void log_take_slowest(uint32_t *write_us, uint32_t *sync_us) {
	*write_us = slowest_write_us;
	*sync_us = slowest_sync_us;
	slowest_write_us = 0;
	slowest_sync_us = 0;
}

void log_stage(const char *fmt, ...) {
	char buf[160];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	memcpy(stage_name, buf, sizeof(stage_name));
	stage_count++;
	log_printf("[stage] %s", buf);
	log_flush();
	screen_stage(buf);
}

const char *log_stage_name(void) {
	return stage_name;
}

int log_stage_count(void) {
	return stage_count;
}

void log_set_last_file(const char *path) {
	size_t len = strlen(path);
	strncpy(last_file, len > 255 ? path + len - 255 : path, 255);
	g_io_activity++;
}

const char *log_last_file(void) {
	return last_file[0] ? last_file : "(none)";
}

void log_fatal(const char *fmt, ...) {
	char buf[0x400];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	log_printf("[FATAL] %s", buf);
	log_flush();
	screen_fatal(buf);
	for (;;)
		plat_sleep_us(1000000);
}

/* [io] every 10 seconds, when anything was read. */
void io_report(void) {
	uint64_t now = plat_time_us();
	if (io_last_report && now - io_last_report < 10000000)
		return;
	if (io_last_report) {
		io_stats_t c = g_io;
		if (c.game_read_bytes != io_prev.game_read_bytes || c.inflate_bytes != io_prev.inflate_bytes ||
		    c.card_bytes != io_prev.card_bytes) {
			log_printf("[io] last %us: game read %u KB in %u ms (%u calls) | card %u KB in %u ms (%u reads, %u seeks, slowest %u ms) | obb cache %u hits, %u blocks loaded, %u direct | inflated %u KB in %u ms (%u calls)",
			           (unsigned)((now - io_last_report) / 1000000),
			           (unsigned)((c.game_read_bytes - io_prev.game_read_bytes) >> 10),
			           (unsigned)((c.game_read_us - io_prev.game_read_us) / 1000),
			           c.game_read_calls - io_prev.game_read_calls,
			           (unsigned)((c.card_bytes - io_prev.card_bytes) >> 10),
			           (unsigned)((c.card_us - io_prev.card_us) / 1000),
			           c.card_reads - io_prev.card_reads, c.card_seeks - io_prev.card_seeks,
			           c.card_slowest_us / 1000,
			           c.obb_hits - io_prev.obb_hits, c.obb_blocks - io_prev.obb_blocks, c.obb_direct - io_prev.obb_direct,
			           (unsigned)((c.inflate_bytes - io_prev.inflate_bytes) >> 10),
			           (unsigned)((c.inflate_us - io_prev.inflate_us) / 1000),
			           c.inflate_calls - io_prev.inflate_calls);
			char more[600];
			int n = 0;
			more[0] = '\0';
			if (c.obb_waits != io_prev.obb_waits)
				n += snprintf(more + n, sizeof(more) - n, " | waited for %u blocks the helper was loading",
				              c.obb_waits - io_prev.obb_waits);
			if (c.deflate_calls != io_prev.deflate_calls && n < (int)sizeof(more))
				n += snprintf(more + n, sizeof(more) - n, " | compressed %u KB in about %u ms (%u calls)",
				              (unsigned)((c.deflate_in - io_prev.deflate_in) >> 10),
				              (unsigned)((c.deflate_us - io_prev.deflate_us) / 1000),
				              c.deflate_calls - io_prev.deflate_calls);
			if (n < (int)sizeof(more))
				n += zahead_report(more + n, (int)sizeof(more) - n);
			if (n > 0)
				log_printf("[io] %s", more + 3);
		}
		io_prev = c;
		g_io.card_slowest_us = 0;
	}
	io_last_report = now;
}
