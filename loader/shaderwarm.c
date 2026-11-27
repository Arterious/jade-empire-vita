#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "log.h"
#include "plat.h"
#include "shaderwarm.h"
#include "usercfg.h"
#include "vitagl_je.h"

#define SW_LIST DATA_PATH "/shader_warm.txt"
#define SW_MAX 1536             /* names followed */
#define SW_KEEP 1024            /* the list is cut back to its newest this many */
#define SW_NAME 160

enum { SW_LISTED, SW_READY, SW_MISSING, SW_USED };

typedef struct {
	uint32_t hash;
	uint8_t state;
	char name[SW_NAME];
	uint8_t *data;
	uint32_t size;
} sw_entry_t;

static int sw_on;
static plat_mutex_t sw_lock;
static sw_entry_t *sw;
static int sw_count;
static uint8_t *sw_handed;          /* given to vitaGL last; freed at the next call */
static uint32_t sw_listed, sw_read, sw_read_kb, sw_read_ms, sw_missing;
static uint32_t st_hits, st_cold, st_new, rp_hits, rp_cold, rp_new;
static volatile int sw_done;

static uint32_t sw_hash(const char *s) {
	uint32_t h = 2166136261u;
	while (*s)
		h = (h ^ (uint8_t)*s++) * 16777619u;
	return h;
}

static sw_entry_t *sw_find(const char *name, uint32_t h) {
	for (int i = 0; i < sw_count; i++)
		if (sw[i].hash == h && strcmp(sw[i].name, name) == 0)
			return &sw[i];
	return NULL;
}

static sw_entry_t *sw_add(const char *name, uint32_t h, uint8_t state) {
	if (sw_count >= SW_MAX || strlen(name) >= SW_NAME)
		return NULL;
	sw_entry_t *e = &sw[sw_count++];
	memset(e, 0, sizeof(*e));
	e->hash = h;
	e->state = state;
	strcpy(e->name, name);
	return e;
}

/* vitaGL-je asks for every cache file it looks up. */
static void *sw_get(const char *fname, uint32_t *size) {
	free(sw_handed);
	sw_handed = NULL;
	if (fname == NULL)
		return NULL;
	uint32_t h = sw_hash(fname);
	uint8_t *data = NULL;
	int is_new = 0;
	plat_mutex_lock(&sw_lock);
	sw_entry_t *e = sw_find(fname, h);
	if (e == NULL) {
		sw_add(fname, h, SW_USED);
		is_new = 1;
	} else if (e->state == SW_READY) {
		data = e->data;
		*size = e->size;
		e->data = NULL;
		e->state = SW_USED;
	} else if (e->state == SW_LISTED) {
		e->state = SW_USED;     /* not read yet: the card, and the thread skips it */
	}
	plat_mutex_unlock(&sw_lock);
	if (data != NULL) {
		sw_handed = data;
		st_hits++;
	} else if (is_new) {
		st_new++;
		size_t n = strlen(fname);
		char *line = malloc(n + 2);
		if (line != NULL) {
			memcpy(line, fname, n);
			line[n] = '\n';
			log_file_append(SW_LIST, line, (int)n + 1, 0);
		}
	} else {
		st_cold++;
	}
	return data;
}

/* Reads the list, then every file on it, oldest names last. */
static void sw_thread(void *arg) {
	(void)arg;
	uint64_t t0 = plat_time_us();
	uint32_t size = 0;
	char *list = plat_read_file(SW_LIST, &size);
	int lines = 0;
	if (list != NULL) {
		/* the newest SW_KEEP names (the end of the file) */
		char *p = list, *end = list + size;
		for (char *q = list; q < end; q++)
			if (*q == '\n')
				lines++;
		int skip = lines > SW_KEEP ? lines - SW_KEEP : 0;
		while (skip > 0 && p < end) {
			char *nl = memchr(p, '\n', end - p);
			p = nl != NULL ? nl + 1 : end;
			skip--;
		}
		if (lines > SW_KEEP) {
			/* write the shorter list back (by the log thread) */
			char *rest = malloc(end - p + 1);
			if (rest != NULL) {
				memcpy(rest, p, end - p);
				log_file_append(SW_LIST, rest, (int)(end - p), 1);
			}
		}
		while (p < end) {
			char *nl = memchr(p, '\n', end - p);
			char *stop = nl != NULL ? nl : end;
			while (stop > p && (stop[-1] == '\r' || stop[-1] == ' '))
				stop--;
			if (stop > p && stop - p < SW_NAME) {
				char name[SW_NAME];
				memcpy(name, p, stop - p);
				name[stop - p] = '\0';
				uint32_t h = sw_hash(name);
				plat_mutex_lock(&sw_lock);
				if (sw_find(name, h) == NULL && sw_add(name, h, SW_LISTED) != NULL)
					sw_listed++;
				plat_mutex_unlock(&sw_lock);
			}
			p = nl != NULL ? nl + 1 : end;
		}
		free(list);
	}
	for (int i = 0;; i++) {
		char name[SW_NAME];
		plat_mutex_lock(&sw_lock);
		if (i >= sw_count) {
			plat_mutex_unlock(&sw_lock);
			break;
		}
		int todo = sw[i].state == SW_LISTED;
		if (todo)
			strcpy(name, sw[i].name);
		plat_mutex_unlock(&sw_lock);
		if (!todo)
			continue;
		uint32_t n = 0;
		uint8_t *data = plat_read_file(name, &n);
		plat_mutex_lock(&sw_lock);
		if (sw[i].state == SW_LISTED) {
			if (data != NULL) {
				sw[i].data = data;
				sw[i].size = n;
				sw[i].state = SW_READY;
				data = NULL;
				sw_read++;
				sw_read_kb += (n + 512) >> 10;
			} else {
				sw[i].state = SW_MISSING;
				sw_missing++;
			}
		}
		plat_mutex_unlock(&sw_lock);
		free(data);
	}
	sw_read_ms = (uint32_t)((plat_time_us() - t0) / 1000);
	sw_done = 1;
	log_printf("[shaders] warm up: %u shader files read into memory (%u KB) in %u ms, %u listed ones gone",
	           sw_read, sw_read_kb, sw_read_ms, sw_missing);
}

void shaderwarm_init(void) {
	if (cfg_get_int("ShaderWarmup", 1) == 0) {
		log_printf("[shaders] warm up off (ShaderWarmup=0)");
		return;
	}
	sw = calloc(SW_MAX, sizeof(sw_entry_t));
	if (sw == NULL || plat_mutex_init(&sw_lock, "je_shwarm") != 0)
		return;
	sw_on = 1;
	vgl_je_shader_cache_get = sw_get;
	if (plat_thread_start("je_shwarm", sw_thread, NULL, 0x4000, 0) != 0)
		sw_done = 1;
}

int shaderwarm_report(char *out, int size) {
	if (!sw_on || size <= 1)
		return 0;
	uint32_t hits = st_hits - rp_hits, cold = st_cold - rp_cold, fresh = st_new - rp_new;
	rp_hits = st_hits;
	rp_cold = st_cold;
	rp_new = st_new;
	if (hits == 0 && cold == 0 && fresh == 0)
		return 0;
	int n = snprintf(out, size, " (warm: %u from memory, %u from the card, %u new)", hits, cold, fresh);
	return n < size ? n : size - 1;
}
