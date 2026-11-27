#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <zlib.h>
#include "log.h"
#include "plat.h"
#include "zahead.h"

io_stats_t g_io;
static int cfg_level = 2;
int cfg_get_int(const char *key, int def) {
	if (!strcmp(key, "InflateAhead")) return cfg_level;
	if (!strcmp(key, "SaveCompression")) return 1;
	return def;
}
int plat_mutex_init(plat_mutex_t *m, const char *n) { (void)n; pthread_mutex_init(&m->m, NULL); m->ok = 1; return 0; }
void plat_mutex_lock(plat_mutex_t *m) { pthread_mutex_lock(&m->m); }
void plat_mutex_unlock(plat_mutex_t *m) { pthread_mutex_unlock(&m->m); }
int plat_signal_init(plat_signal_t *s, const char *n) { (void)n; sem_init(&s->s, 0, 0); s->id = 1; return 0; }
void plat_signal_raise(plat_signal_t *s) { int v; sem_getvalue(&s->s, &v); if (v < 1) sem_post(&s->s); }
void plat_signal_wait(plat_signal_t *s, uint32_t us) {
	struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (long)(us % 1000000) * 1000; ts.tv_sec += us / 1000000 + ts.tv_nsec / 1000000000; ts.tv_nsec %= 1000000000;
	sem_timedwait(&s->s, &ts);
}
typedef struct { void (*f)(void *); void *a; } tstart_t;
static void *tramp(void *p) { tstart_t t = *(tstart_t *)p; free(p); t.f(t.a); return NULL; }
int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int hp) {
	(void)name; (void)stack; (void)hp; pthread_t th; tstart_t *t = malloc(sizeof *t); t->f = entry; t->a = arg;
	return pthread_create(&th, NULL, tramp, t) == 0 ? 0 : -1;
}
uint64_t plat_time_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000000ull + ts.tv_nsec / 1000; }
int plat_thread_id(void) { return (int)syscall(SYS_gettid); }
void plat_sleep_us(uint32_t us) { usleep(us); }

/* ---- the synthetic OBB ---- */
#define NFILES 40
static uint8_t *obb_data; static uint64_t obb_size;
typedef struct { uint64_t begin; uint32_t usize; uint32_t chunk; uint32_t nchunks; uint64_t *cbegin; uint32_t *csize; uint8_t *plain; } tfile_t;
static tfile_t files[NFILES];
static pthread_mutex_t rr_lock = PTHREAD_MUTEX_INITIALIZER;
#define RR 8
static struct { int thid; const uint8_t *dst; uint32_t len; uint64_t pos; } rr[RR]; static unsigned rr_next;
static int obb_reads_from_cache;

int obb_where(const void *ptr, uint32_t len, int *obb, uint64_t *pos) {
	const uint8_t *p = ptr; int thid = plat_thread_id(), f = 0;
	pthread_mutex_lock(&rr_lock);
	for (unsigned i = 0; i < RR; i++) {
		unsigned k = (rr_next - 1 - i) % RR;
		if (rr[k].len && rr[k].thid == thid && p >= rr[k].dst && p + len <= rr[k].dst + rr[k].len) {
			*obb = 0; *pos = rr[k].pos + (p - rr[k].dst); f = 1; break;
		}
	}
	pthread_mutex_unlock(&rr_lock);
	return f;
}
int obb_read_at(int obb, uint64_t pos, void *dst, uint32_t len, uint64_t *hint) {
	(void)hint; if (obb != 0 || pos >= obb_size) return 0;
	if (pos + len > obb_size) len = obb_size - pos;
	memcpy(dst, obb_data + pos, len); __sync_fetch_and_add(&obb_reads_from_cache, 1);
	return len;
}
/* the game's fread on the OBB */
static uint32_t game_fread(uint8_t *dst, uint64_t pos, uint32_t len) {
	if (pos >= obb_size) return 0;
	if (pos + len > obb_size) len = obb_size - pos;
	memcpy(dst, obb_data + pos, len);
	pthread_mutex_lock(&rr_lock);
	unsigned k = rr_next++ % RR; rr[k].thid = plat_thread_id(); rr[k].dst = dst; rr[k].len = len; rr[k].pos = pos;
	pthread_mutex_unlock(&rr_lock);
	return len;
}

static uint32_t rnd32(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return (uint32_t)*s; }

static void build_obb(void) {
	uint64_t seed = 12345;
	size_t cap = 64 << 20; obb_data = malloc(cap); obb_size = 0;
	for (int i = 0; i < NFILES; i++) {
		tfile_t *f = &files[i];
		f->usize = 1000 + rnd32(&seed) % (300 * 1024);
		uint32_t pick = rnd32(&seed) % 10;
		f->chunk = pick < 7 ? 4096 : pick < 9 ? 16384 : 65536;
		f->plain = malloc(f->usize);
		/* compressible: words from a small vocabulary plus noise */
		for (uint32_t j = 0; j < f->usize; j++) {
			uint32_t r = rnd32(&seed);
			f->plain[j] = (r % 7 == 0) ? (uint8_t)r : "abcdefgh ijklmnop"[(j / 3 + (r >> 8) % 3) % 17];
		}
		f->nchunks = (f->usize + f->chunk - 1) / f->chunk;
		f->cbegin = malloc(sizeof(uint64_t) * f->nchunks); f->csize = malloc(4 * f->nchunks);
		/* some padding junk between files */
		uint32_t pad = rnd32(&seed) % 300; for (uint32_t j = 0; j < pad; j++) obb_data[obb_size++] = (uint8_t)rnd32(&seed);
		f->begin = obb_size;
		for (uint32_t c = 0; c < f->nchunks; c++) {
			uint32_t n = c + 1 < f->nchunks ? f->chunk : f->usize - c * f->chunk;
			uLongf out = compressBound(n);
			compress2(obb_data + obb_size, &out, f->plain + c * f->chunk, n, 6);
			f->cbegin[c] = obb_size - f->begin; f->csize[c] = out; obb_size += out;
		}
	}
	printf("obb: %llu bytes, %d files\n", (unsigned long long)obb_size, NFILES);
}

/* ---- RawCompressed (read side) ---- */
#define INCAP 0x10000
typedef struct {
	uint64_t src_base;      /* the Sub stream's base in the OBB (file begin) */
	uint32_t cbegin, csize, usize; /* +8, +0xc, +0x10 */
	uint32_t cpos, upos;    /* +0x14, +0x18 */
	z_stream zs;            /* +0x1c */
	uint8_t *inbuf, *cursor, *end;
	uint8_t *skipbuf;
} raw_t;
static void raw_begin(raw_t *r, uint64_t base, uint32_t cb, uint32_t cs, uint32_t us) {
	r->src_base = base; r->cbegin = cb; r->csize = cs; r->usize = us; r->cpos = r->upos = 0;
	r->inbuf = malloc(INCAP); r->cursor = r->end = r->inbuf; r->skipbuf = malloc(INCAP);
	memset(&r->zs, 0, sizeof r->zs);
	je_inflateInit_(&r->zs, ZLIB_VERSION, sizeof(z_stream));
}
static void raw_restart(raw_t *r, uint32_t cb, uint32_t cs, uint32_t us) {
	r->cbegin = cb; r->csize = cs; r->usize = us; r->cpos = r->upos = 0; r->cursor = r->end = r->inbuf;
	je_inflateReset(&r->zs);
}
static uint32_t raw_read(raw_t *r, uint8_t *dst, uint32_t len) {
	uint32_t total = 0; int res = 0; uint32_t avail_in = r->end - r->cursor; uint8_t *out = dst; uint32_t want = len;
	for (;;) {
		if (res != 0 || want == 0) break;
		if (avail_in == 0) {
			r->cursor = r->end = r->inbuf;
			uint32_t n = r->csize - r->cpos; if (n > INCAP) n = INCAP;
			{ extern volatile long g_refills, g_empty_refills; __sync_fetch_and_add(&g_refills, 1); if (n == 0) __sync_fetch_and_add(&g_empty_refills, 1); }
			avail_in = game_fread(r->inbuf, r->src_base + r->cbegin + r->cpos, n);
			r->end += avail_in; r->cpos += avail_in;
		}
		r->zs.next_in = r->cursor; r->zs.avail_in = avail_in; r->zs.next_out = out; r->zs.avail_out = want;
		res = je_inflate(&r->zs, 0);
		if (res == Z_BUF_ERROR) break;
		uint32_t got = want - r->zs.avail_out;
		r->upos += got; total += got;
		r->cursor = r->zs.next_in; avail_in = r->zs.avail_in; out = r->zs.next_out; want = r->zs.avail_out;
		if (res < 0) { printf("inflate error %d\n", res); exit(1); }
	}
	return total;
}
static void raw_seek(raw_t *r, uint32_t n) {   /* RawCompressed::offset(n) */
	if (n > r->usize) n = r->usize;
	r->cpos = r->upos = 0; r->cursor = r->end = r->inbuf;
	je_inflateReset(&r->zs);
	while (n) { uint32_t k = n < INCAP ? n : INCAP; uint32_t got = raw_read(r, r->skipbuf, k); if (!got) break; n -= got; }
}
static void raw_end(raw_t *r) { je_inflateEnd(&r->zs); free(r->inbuf); free(r->skipbuf); }

/* ---- ChunkCompressed ---- */
typedef struct { raw_t raw; tfile_t *f; uint32_t chunk; } chunked_t;
static void ch_open(chunked_t *c, tfile_t *f) {
	c->f = f; c->chunk = 0;
	uint32_t us = f->nchunks > 1 ? f->chunk : f->usize;
	raw_begin(&c->raw, f->begin, f->cbegin[0], f->csize[0], us);
}
static uint32_t ch_usize(chunked_t *c, uint32_t i) { tfile_t *f = c->f; return i + 1 < f->nchunks ? f->chunk : f->usize - i * f->chunk; }
static void ch_restart_on(chunked_t *c, uint32_t i) { c->chunk = i; raw_restart(&c->raw, c->f->cbegin[i], c->f->csize[i], ch_usize(c, i)); }
static uint32_t ch_read(chunked_t *c, uint8_t *dst, uint32_t len) {
	uint32_t total = 0, chunk = c->f->chunk;
	while (len) {
		uint32_t in_chunk = chunk - (c->raw.upos % chunk);
		uint32_t n = in_chunk < len ? in_chunk : len;
		uint32_t got = raw_read(&c->raw, dst, n);
		if (!got) break;
		total += got; dst += got; len -= got;
		if (got == in_chunk) {
			if (c->chunk + 1 >= c->f->nchunks) break;
			ch_restart_on(c, c->chunk + 1);
		}
	}
	return total;
}
static uint32_t ch_tell(chunked_t *c) { return c->chunk * c->f->chunk + c->raw.upos; }
static void ch_seek(chunked_t *c, uint32_t pos) {
	uint32_t i = pos / c->f->chunk; if (i >= c->f->nchunks) i = c->f->nchunks - 1;
	ch_restart_on(c, i);
	raw_seek(&c->raw, pos - i * c->f->chunk);
}

/* ---- readers ---- */
static volatile int failures;
static uint32_t work_ns;
typedef struct { int id; int rounds; uint64_t seed; } rdr_t;
static void *reader(void *p) {
	rdr_t *rd = p; uint8_t *buf = malloc(1 << 20);
	for (int round = 0; round < rd->rounds; round++) {
		tfile_t *f = &files[rnd32(&rd->seed) % NFILES];
		chunked_t c; ch_open(&c, f);
		uint32_t pos = 0;
		while (pos < f->usize) {
			uint32_t r = rnd32(&rd->seed) % 100;
			uint32_t len = r < 70 ? 1 + rnd32(&rd->seed) % 8 : r < 90 ? 1 + rnd32(&rd->seed) % 300 : r < 97 ? 1 + rnd32(&rd->seed) % 40000 : 1 + rnd32(&rd->seed) % 300000;
			if (rnd32(&rd->seed) % 200 == 0) { /* seek */
				pos = rnd32(&rd->seed) % f->usize; ch_seek(&c, pos);
				if (ch_tell(&c) != pos) { printf("tell mismatch\n"); failures++; }
			}
			uint32_t got = ch_read(&c, buf, len);
			uint32_t expect = f->usize - pos < len ? f->usize - pos : len;
			if (got != expect || memcmp(buf, f->plain + pos, got)) {
				printf("reader %d: MISMATCH file %ld pos %u len %u got %u expect %u\n", rd->id, (long)(f - files), pos, len, got, expect);
				failures++; break;
			}
			pos += got;
			if (got == 0) break;
			if (work_ns) { uint64_t until = plat_time_us() * 1000 + (uint64_t)got * work_ns + 500; struct timespec ts; do clock_gettime(CLOCK_MONOTONIC, &ts); while ((uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec < until); }
		}
		raw_end(&c.raw);
	}
	free(buf);
	return NULL;
}

/* a save-like stream: one zlib stream (not OBB), tiny reads */
static void save_test(void) {
	uint32_t n = 3 << 20; uint8_t *plain = malloc(n); uint64_t seed = 99;
	for (uint32_t i = 0; i < n; i++) plain[i] = "save game data "[(i + rnd32(&seed) % 2) % 15];
	uLongf cl = compressBound(n); uint8_t *cd = malloc(cl); compress2(cd, &cl, plain, n, 6);
	/* emulate RawCompressed over a memory "file" (not through game_fread) */
	z_stream zs; memset(&zs, 0, sizeof zs); je_inflateInit_(&zs, ZLIB_VERSION, sizeof zs);
	uint8_t *out = malloc(n); uint32_t pos = 0, cpos = 0; uint8_t inbuf[INCAP]; uint8_t *cur = inbuf; uint32_t avail = 0;
	while (pos < n) {
		uint32_t want = 1 + rnd32(&seed) % 6; if (want > n - pos) want = n - pos;
		uint32_t got_total = 0; int res = 0; uint8_t *o = out + pos; uint32_t w = want;
		for (;;) {
			if (res != 0 || w == 0) break;
			if (avail == 0) { uint32_t k = cl - cpos; if (k > INCAP) k = INCAP; memcpy(inbuf, cd + cpos, k); cpos += k; cur = inbuf; avail = k; }
			zs.next_in = cur; zs.avail_in = avail; zs.next_out = o; zs.avail_out = w;
			res = je_inflate(&zs, 0);
			if (res == Z_BUF_ERROR) break;
			uint32_t got = w - zs.avail_out; got_total += got; cur = zs.next_in; avail = zs.avail_in; o = zs.next_out; w = zs.avail_out;
			if (res < 0) { printf("save inflate error %d\n", res); exit(1); }
		}
		if (got_total != want) { printf("save short read %u of %u at %u (res %d)\n", got_total, want, pos, res); failures++; break; }
		pos += got_total;
	}
	if (memcmp(out, plain, n)) { printf("save MISMATCH\n"); failures++; }
	je_inflateEnd(&zs);
	free(plain); free(cd); free(out);
}

/* many files open at once, read in turns (more streams than zahead follows) */
static void interleaved_test(int nopen) {
	chunked_t *cs = calloc(nopen, sizeof *cs); uint32_t *pos = calloc(nopen, 4); uint64_t seed = 4242;
	uint8_t *buf = malloc(70000);
	for (int i = 0; i < nopen; i++) ch_open(&cs[i], &files[i % NFILES]);
	int open_left = nopen;
	while (open_left) {
		for (int i = 0; i < nopen; i++) {
			tfile_t *f = cs[i].f; if (pos[i] >= f->usize) continue;
			uint32_t len = 1 + rnd32(&seed) % (rnd32(&seed) % 4 ? 16 : 20000);
			uint32_t got = ch_read(&cs[i], buf, len);
			uint32_t expect = f->usize - pos[i] < len ? f->usize - pos[i] : len;
			if (got != expect || memcmp(buf, f->plain + pos[i], got)) { printf("interleaved MISMATCH\n"); failures++; return; }
			pos[i] += got;
			if (pos[i] >= f->usize) { open_left--; raw_end(&cs[i].raw); }
		}
	}
	free(cs); free(pos); free(buf);
}

volatile long g_refills, g_empty_refills;
static void print_refills(void) { printf("refills %ld, of them empty %ld\n", g_refills, g_empty_refills); }
int main(int argc, char **argv) {
	atexit(print_refills);
	cfg_level = argc > 1 ? atoi(argv[1]) : 2;
	int threads = argc > 2 ? atoi(argv[2]) : 2;
	work_ns = argc > 3 ? atoi(argv[3]) : 0;
	build_obb();
	zahead_init();
	uint64_t t0 = plat_time_us();
	save_test();
	uint64_t t1 = plat_time_us();
	pthread_t th[8]; rdr_t rd[8];
	for (int i = 0; i < threads; i++) { rd[i].id = i; rd[i].rounds = work_ns ? 40 : 150; rd[i].seed = 777 + i * 31; pthread_create(&th[i], NULL, reader, &rd[i]); }
	for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
	if (!getenv("NOIL")) interleaved_test(70);
	uint64_t t2 = plat_time_us();
	char line[1024]; line[0] = 0; zahead_report(line, sizeof line);
	printf("level %d: save %llu ms, readers %llu ms, inflate calls %u%s\n", cfg_level, (unsigned long long)(t1 - t0) / 1000,
	       (unsigned long long)(t2 - t1) / 1000, g_io.inflate_calls, line);
	printf("%s\n", failures ? "FAILED" : "all bytes match");
	return failures != 0;
}
