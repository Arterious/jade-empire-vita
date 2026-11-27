#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "log.h"
#include "plat.h"
#include "usercfg.h"
#include "zahead.h"

#define ZA_STREAMS    128           /* streams followed at once (the game keeps 60 to 70 open) */
#define ZA_KEEP_BUFS  32            /* fill buffers kept for later streams when one ends */
#define ZA_BUF        0x10000       /* what one zlib call fills */
#define ZA_SMALL      0x4000        /* requests below this are served from it */
#define ZA_CHUNKS     192           /* ready chunks */
#define ZA_READY_MAX  (6u << 20)    /* their bytes (compressed and unpacked) at most */
#define ZA_AHEAD      (384u << 10)  /* unpacked bytes ready ahead of one reader, at most */
#define ZA_AHEAD_MIN  (64u << 10)   /* ahead of a new reader: grows with what it takes */
#define ZA_CURSORS    4             /* readers the helper follows */
#define ZA_CHUNK_MAX  (1u << 20)    /* a longer stream is not a chunk */
#define ZA_WINDOW     0x8000        /* the helper reads compressed data in pieces of this */

typedef struct {
	z_streamp strm;             /* the caller's stream; NULL: a free entry */
	volatile uint8_t busy;      /* a thread is in je_inflate with it */
	uint8_t fresh;              /* no inflate call since the stream (re)started */
	uint8_t held;               /* a ready chunk's last input byte is still the caller's */
	int8_t wbits;
	int8_t origin_cursor;       /* the cursor started at this chunk, -1: none */
	int pending;                /* Z_OK, else what to return once the buffer is empty */
	uint8_t *buf;               /* ZA_BUF, allocated on first use, kept for the next stream */
	uint8_t *ext;               /* a ready chunk being served (freed when used up) */
	const uint8_t *data;        /* buf or ext */
	uint32_t rd, len;           /* data[rd..len) not yet given to the caller */
	uint32_t origin_gen;
	int origin_obb;
	uint64_t origin_pos;        /* where the chunk the game unpacks itself starts */
	uint64_t origin_guess;      /* where the cursor was started: the end of its first read */
	uint32_t stamp;
} za_stream_t;

typedef struct {
	uint8_t used;
	int8_t cursor;
	uint8_t obb;
	uint32_t gen;               /* the cursor's generation when unpacked */
	uint64_t pos;               /* where its compressed bytes start in the OBB */
	uint32_t comp_len, out_len;
	uint8_t *comp, *out;
	uint32_t stamp;
} za_chunk_t;

typedef struct {
	uint8_t active, busy, failed;
	int8_t wbits;
	int obb;
	uint32_t gen;               /* changes when the cursor moves elsewhere */
	uint64_t start_pos;         /* where it started */
	uint64_t next_pos;          /* where the next chunk starts */
	uint32_t ahead;             /* unpacked bytes ready, not yet taken */
	uint32_t taken;             /* unpacked bytes the game took since the cursor started */
	uint32_t stamp;
	uint64_t hint;              /* the block cache's sequential state */
} za_cursor_t;

static int za_level;
static int za_save_level = 1;
static int za_ok;
static plat_mutex_t za_lock;
static plat_signal_t za_wake;
static za_stream_t za_streams[ZA_STREAMS];
static za_chunk_t za_chunks[ZA_CHUNKS];
static za_cursor_t za_cursors[ZA_CURSORS];
static uint32_t za_clock;
static uint32_t za_ready_bytes;
static uint32_t za_bufs;               /* fill buffers allocated */

/* statistics for the [io] line */
static uint32_t st_served, st_fills, st_passed, st_untracked;
static uint32_t st_hits, st_misses, st_wrong, st_not_obb, st_regrets, st_partial;
static uint32_t st_helper_chunks, st_helper_fail, st_helper_stale, st_dropped;
static uint64_t st_served_bytes, st_hit_bytes, st_helper_bytes, st_helper_us;

static int timed_inflate(z_streamp strm, int flush) {
	uint64_t t0 = plat_time_us();
	uLong before = strm->total_out;
	int r = inflate(strm, flush);
	uint64_t t1 = plat_time_us();
	g_io.inflate_us += t1 - t0;
	g_io.inflate_bytes += (uint32_t)(strm->total_out - before);
	g_io.inflate_calls++;
	return r;
}

/* ---- the streams ---- */

static za_stream_t *za_last;           /* the game reads one stream many times in a row */

static za_stream_t *za_find_locked(z_streamp strm) {
	if (za_last != NULL && za_last->strm == strm)
		return za_last;
	for (int i = 0; i < ZA_STREAMS; i++)
		if (za_streams[i].strm == strm)
			return za_last = &za_streams[i];
	return NULL;
}

/* Back to "nothing buffered". The caller owns the stream (or holds the
 * lock and it is not busy). */
static void za_clear(za_stream_t *e) {
	if (e->ext != NULL) {
		free(e->ext);
		e->ext = NULL;
	}
	e->data = NULL;
	e->rd = e->len = 0;
	e->pending = Z_OK;
	e->fresh = 1;
	e->held = 0;
	e->origin_cursor = -1;
}

/* A stream starts (inflateInit) or starts again (inflateReset). */
static void za_attach(z_streamp strm, int wbits) {
	if (!za_ok)
		return;
	plat_mutex_lock(&za_lock);
	za_stream_t *e = za_find_locked(strm);
	if (e == NULL) {
		za_stream_t *victim = NULL;
		for (int i = 0; i < ZA_STREAMS; i++) {
			za_stream_t *c = &za_streams[i];
			if (c->strm == NULL) {
				e = c;
				break;
			}

			if (__atomic_load_n(&c->busy, __ATOMIC_ACQUIRE) || c->rd != c->len || c->pending != Z_OK)
				continue;
			if (victim == NULL || c->stamp < victim->stamp)
				victim = c;
		}
		if (e == NULL)
			e = victim;
		if (e == NULL) {
			plat_mutex_unlock(&za_lock);
			st_untracked++;
			return;
		}
		e->strm = strm;
		e->wbits = MAX_WBITS;
	}
	za_clear(e);
	if (wbits != 0)
		e->wbits = (int8_t)wbits;
	e->stamp = ++za_clock;
	plat_mutex_unlock(&za_lock);
}

static void za_detach(z_streamp strm) {
	if (!za_ok)
		return;
	uint8_t *ext = NULL, *buf = NULL;
	plat_mutex_lock(&za_lock);
	za_stream_t *e = za_find_locked(strm);
	if (e != NULL) {
		if (e->buf != NULL && __atomic_load_n(&za_bufs, __ATOMIC_RELAXED) > ZA_KEEP_BUFS) {
			buf = e->buf;
			e->buf = NULL;
			__atomic_sub_fetch(&za_bufs, 1, __ATOMIC_RELAXED);
		}
		ext = e->ext;
		e->ext = NULL;
		e->data = NULL;
		e->rd = e->len = 0;
		e->pending = Z_OK;
		e->origin_cursor = -1;
		e->strm = NULL;         /* the buffer stays for the next stream */
	}
	plat_mutex_unlock(&za_lock);
	free(ext);
	free(buf);
}

/* ---- ready chunks and cursors (under za_lock) ---- */

static za_chunk_t *chunk_find(int obb, uint64_t pos) {
	for (int i = 0; i < ZA_CHUNKS; i++) {
		za_chunk_t *c = &za_chunks[i];
		if (c->used && c->obb == obb && c->pos == pos)
			return c;
	}
	return NULL;
}

/* Removes a chunk; its buffers are freed unless taken (set to NULL). */
static void chunk_remove(za_chunk_t *c) {
	za_cursor_t *k = &za_cursors[c->cursor];
	if (k->gen == c->gen)
		k->ahead = k->ahead > c->out_len ? k->ahead - c->out_len : 0;
	za_ready_bytes -= c->comp_len + c->out_len;
	free(c->comp);
	free(c->out);
	c->comp = c->out = NULL;
	c->used = 0;
}

/* A free slot with room for `need` more bytes: the oldest ready chunks go
 * (they were unpacked for a reader that went elsewhere). NULL: no room. */
static za_chunk_t *chunk_slot(uint32_t need) {
	for (;;) {
		za_chunk_t *free_slot = NULL, *oldest = NULL;
		for (int i = 0; i < ZA_CHUNKS; i++) {
			za_chunk_t *c = &za_chunks[i];
			if (!c->used) {
				if (free_slot == NULL)
					free_slot = c;
			} else if (oldest == NULL || c->stamp < oldest->stamp) {
				oldest = c;
			}
		}
		if (free_slot != NULL && za_ready_bytes + need <= ZA_READY_MAX)
			return free_slot;
		if (oldest == NULL)
			return NULL;
		chunk_remove(oldest);
		st_dropped++;
	}
}

static void cursor_restart(za_cursor_t *k, int obb, int wbits, uint64_t at) {
	k->active = 1;
	k->failed = 0;
	k->obb = obb;
	k->wbits = (int8_t)wbits;
	k->gen++;
	k->start_pos = k->next_pos = at;
	k->ahead = 0;
	k->taken = 0;
	k->hint = ~(uint64_t)0;
}

static za_cursor_t *cursor_follow(int obb, int wbits, uint64_t pos, uint64_t next) {
	za_cursor_t *k = NULL;
	for (int i = 0; i < ZA_CURSORS; i++) {
		za_cursor_t *c = &za_cursors[i];
		if (c->active && !c->failed && c->obb == obb && c->start_pos <= next && next <= c->next_pos) {
			k = c;
			break;
		}
	}
	if (k == NULL) {
		for (int i = 0; i < ZA_CURSORS; i++) {
			za_cursor_t *c = &za_cursors[i];
			if (c->active && c->obb == obb && (c->next_pos == pos || c->start_pos == pos)) {
				k = c;
				break;
			}
		}
		if (k == NULL) {
			for (int i = 0; i < ZA_CURSORS; i++) {
				za_cursor_t *c = &za_cursors[i];
				if (k == NULL || !c->active || (k->active && c->stamp < k->stamp))
					k = c;
				if (!c->active)
					break;
			}
		}
		cursor_restart(k, obb, wbits, next);
	}
	k->stamp = ++za_clock;
	return k;
}

static void za_take_ready(za_stream_t *e, z_streamp strm) {
	int obb;
	uint64_t pos;
	if (!obb_where(strm->next_in, strm->avail_in, &obb, &pos)) {
		st_not_obb++;
		return;
	}
	uint8_t *out = NULL;
	uint32_t out_len = 0, comp_len = 0;
	plat_mutex_lock(&za_lock);
	za_chunk_t *c = chunk_find(obb, pos);
	if (c != NULL) {
		if (c->comp_len > strm->avail_in) {
			st_partial++;           /* the game holds only part of it: unpack it there */
			chunk_remove(c);
		} else if (memcmp(c->comp, strm->next_in, c->comp_len) == 0) {
			out = c->out;
			out_len = c->out_len;
			comp_len = c->comp_len;
			c->out = NULL;              /* taken: chunk_remove leaves it */
			chunk_remove(c);
		} else {
			st_wrong++;
			chunk_remove(c);
		}
	}
	if (out != NULL) {
		za_cursor_t *k = cursor_follow(obb, e->wbits, pos, pos + comp_len);
		if (k->taken < ZA_AHEAD)
			k->taken += out_len;
	} else {
		uint64_t guess = pos + strm->avail_in;
		za_cursor_t *k = cursor_follow(obb, e->wbits, pos, guess);
		if (k->start_pos == guess) {
			e->origin_obb = obb;
			e->origin_pos = pos;
			e->origin_guess = guess;
			e->origin_cursor = (int8_t)(k - za_cursors);
			e->origin_gen = k->gen;
		}
	}
	plat_mutex_unlock(&za_lock);
	plat_signal_raise(&za_wake);

	if (out != NULL) {
		e->ext = out;
		e->data = out;
		e->rd = 0;
		e->len = out_len;
		e->pending = Z_STREAM_END;

		uint32_t take = comp_len;
		if (strm->avail_in == comp_len && comp_len > 1) {
			take--;
			e->held = 1;
		}
		strm->next_in += take;
		strm->avail_in -= take;
		strm->total_in += take;
		st_hits++;
		st_hit_bytes += out_len;
	} else {
		st_misses++;
	}
}

static void za_note_end(za_stream_t *e, z_streamp strm) {
	if (e->origin_cursor < 0)
		return;
	uint64_t end = e->origin_pos + strm->total_in;
	int moved = 0;
	plat_mutex_lock(&za_lock);
	za_cursor_t *k = &za_cursors[e->origin_cursor];
	if (k->gen == e->origin_gen && k->obb == e->origin_obb && k->start_pos == e->origin_guess &&
	    end != e->origin_guess) {
		cursor_restart(k, k->obb, k->wbits, end);
		moved = 1;
		st_regrets++;
	}
	plat_mutex_unlock(&za_lock);
	e->origin_cursor = -1;
	if (moved)
		plat_signal_raise(&za_wake);
}

/* ---- inflate ---- */

/* A ready chunk's output has all gone out: its last input byte goes too. */
static inline void za_eat_held(za_stream_t *e, z_streamp strm) {
	if (e->held && strm->avail_in != 0) {
		strm->next_in++;
		strm->avail_in--;
		strm->total_in++;
	}
	e->held = 0;
}

static int za_inflate(za_stream_t *e, z_streamp strm, int flush) {
	int progress = 0;

	if (e->fresh) {
		e->fresh = 0;
		if (za_level >= 2 && strm->avail_in != 0 && flush == Z_NO_FLUSH)
			za_take_ready(e, strm);
	}
	for (;;) {
		uint32_t left = e->len - e->rd;
		if (left != 0) {
			uint32_t n = left < strm->avail_out ? left : strm->avail_out;
			if (n != 0) {
				memcpy(strm->next_out, e->data + e->rd, n);
				strm->next_out += n;
				strm->avail_out -= n;
				strm->total_out += n;
				e->rd += n;
				progress = 1;
				st_served++;
				st_served_bytes += n;
			}
			if (e->rd < e->len)
				return Z_OK;            /* the caller's buffer is full */
			if (e->ext != NULL) {
				free(e->ext);
				e->ext = NULL;
			}
			e->data = NULL;
			e->rd = e->len = 0;
			za_eat_held(e, strm);
			if (e->pending != Z_OK)
				return e->pending;      /* the stream's last byte went out now */
			if (strm->avail_out == 0)
				return Z_OK;
		} else if (e->pending != Z_OK) {
			za_eat_held(e, strm);
			return e->pending;          /* ended (or failed) before */
		}

		/* nothing buffered, and the stream goes on */
			if (e->buf == NULL && strm->avail_out < ZA_SMALL && flush == Z_NO_FLUSH &&
		    (e->buf = malloc(ZA_BUF)) != NULL)
			__atomic_add_fetch(&za_bufs, 1, __ATOMIC_RELAXED);
		if (strm->avail_out >= ZA_SMALL || flush != Z_NO_FLUSH || e->buf == NULL) {
			int r = timed_inflate(strm, flush);
			st_passed++;
			if (r == Z_STREAM_END)
				za_note_end(e, strm);
			if (r == Z_BUF_ERROR && progress)
				r = Z_OK;
			return r;
		}
		Bytef *out = strm->next_out;
		uInt out_avail = strm->avail_out;
		uLong total = strm->total_out;

		uInt hold = strm->avail_in > 1 ? 1 : 0;
		strm->avail_in -= hold;
		strm->next_out = e->buf;
		strm->avail_out = ZA_BUF;
		int r = timed_inflate(strm, flush);
		strm->avail_in += hold;
		uint32_t got = ZA_BUF - strm->avail_out;
		strm->next_out = out;
		strm->avail_out = out_avail;
		strm->total_out = total;
		st_fills++;
		if (r == Z_STREAM_END)
			za_note_end(e, strm);
		if (got == 0) {
			if (r == Z_BUF_ERROR)
				return progress ? Z_OK : Z_BUF_ERROR;
			if (r != Z_OK)
				e->pending = r;
			return r;                   /* Z_OK: it took input only */
		}
		e->data = e->buf;
		e->rd = 0;
		e->len = got;
		if (r != Z_OK && r != Z_BUF_ERROR)
			e->pending = r;             /* Z_STREAM_END, or an error */
	}
}

int je_inflate(z_streamp strm, int flush) {
	if (za_level == 0 || !za_ok)
		return timed_inflate(strm, flush);
	plat_mutex_lock(&za_lock);
	za_stream_t *e = za_find_locked(strm);
	if (e != NULL) {
		e->busy = 1;
		e->stamp = ++za_clock;
	}
	plat_mutex_unlock(&za_lock);
	if (e == NULL)
		return timed_inflate(strm, flush);
	int r = za_inflate(e, strm, flush);
	__atomic_store_n(&e->busy, 0, __ATOMIC_RELEASE);
	return r;
}

int je_inflateInit_(z_streamp strm, const char *version, int stream_size) {
	int r = inflateInit_(strm, version, stream_size);
	if (r == Z_OK && za_level != 0)
		za_attach(strm, MAX_WBITS);
	return r;
}

int je_inflateInit2_(z_streamp strm, int window_bits, const char *version, int stream_size) {
	int r = inflateInit2_(strm, window_bits, version, stream_size);
	if (r == Z_OK && za_level != 0)
		za_attach(strm, window_bits);
	return r;
}

int je_inflateReset(z_streamp strm) {
	int r = inflateReset(strm);
	if (r == Z_OK && za_level != 0)
		za_attach(strm, 0);
	return r;
}

int je_inflateEnd(z_streamp strm) {
	if (za_level != 0)
		za_detach(strm);
	return inflateEnd(strm);
}

/* ---- the helper ---- */

typedef struct {
	z_stream zs;
	int zs_wbits;               /* 0: zs not set up */
	uint8_t *win;               /* compressed bytes read last */
	int win_obb;
	uint64_t win_pos;
	uint32_t win_len;
} za_helper_t;

static int za_unpack(za_helper_t *h, int obb, uint64_t pos, int wbits, uint64_t *hint,
                     uint8_t **comp_out, uint32_t *comp_len, uint8_t **out_out, uint32_t *out_len) {
	z_stream *zs = &h->zs;
	if (h->zs_wbits != wbits) {
		if (h->zs_wbits != 0)
			inflateEnd(zs);
		memset(zs, 0, sizeof(*zs));
		h->zs_wbits = 0;
		if (inflateInit2(zs, wbits) != Z_OK)
			return 0;
		h->zs_wbits = wbits;
	} else if (inflateReset(zs) != Z_OK) {
		return 0;
	}
	uint32_t out_cap = 0x4000, comp_cap = 0x2000, comp_have = 0;
	uint8_t *out = malloc(out_cap), *comp = malloc(comp_cap);
	uint64_t at = pos;
	int ok = 0;
	if (out == NULL || comp == NULL)
		goto done;
	zs->next_out = out;
	zs->avail_out = out_cap;
	zs->avail_in = 0;
	for (;;) {
		if (zs->avail_in == 0) {
			if (!(h->win_obb == obb && at >= h->win_pos && at < h->win_pos + h->win_len)) {
				int n = obb_read_at(obb, at, h->win, ZA_WINDOW, hint);
				if (n <= 0)
					break;
				h->win_obb = obb;
				h->win_pos = at;
				h->win_len = (uint32_t)n;
			}
			uint32_t off = (uint32_t)(at - h->win_pos), n = h->win_len - off;
			if (comp_have + n > comp_cap) {
				if (comp_have + n > ZA_CHUNK_MAX)
					break;
				uint32_t cap = comp_cap * 2 > comp_have + n ? comp_cap * 2 : comp_have + n;
				uint8_t *grown = realloc(comp, cap);
				if (grown == NULL)
					break;
				comp = grown;
				comp_cap = cap;
			}
			memcpy(comp + comp_have, h->win + off, n);
			zs->next_in = comp + comp_have;
			zs->avail_in = n;
			comp_have += n;
			at += n;
		}
		if (zs->avail_out == 0) {
			if (out_cap >= ZA_CHUNK_MAX)
				break;
			uint8_t *grown = realloc(out, out_cap * 2);
			if (grown == NULL)
				break;
			out = grown;
			zs->next_out = out + out_cap;
			zs->avail_out = out_cap;
			out_cap *= 2;
		}
		int r = inflate(zs, Z_NO_FLUSH);
		if (r == Z_STREAM_END) {
			ok = 1;
			break;
		}
		if (r != Z_OK)
			break;
	}
done:
	if (!ok || zs->total_out == 0) {
		free(out);
		free(comp);
		return 0;
	}
	*comp_len = (uint32_t)zs->total_in;
	*out_len = (uint32_t)zs->total_out;
	uint8_t *small = realloc(comp, *comp_len);
	*comp_out = small != NULL ? small : comp;
	*out_out = out;
	return 1;
}

static void za_thread(void *arg) {
	(void)arg;
	za_helper_t h;
	memset(&h, 0, sizeof(h));
	h.win = malloc(ZA_WINDOW);
	h.win_obb = -1;
	if (h.win == NULL)
		return;
	for (;;) {
		plat_mutex_lock(&za_lock);
		za_cursor_t *k = NULL;
		for (int i = 0; i < ZA_CURSORS; i++) {
			za_cursor_t *c = &za_cursors[i];
			/* a reader gets as much ahead as twice what it took, so one that
			 * reads a single piece and goes elsewhere costs little */
			uint32_t allow = ZA_AHEAD_MIN + 2 * c->taken;
			if (allow > ZA_AHEAD)
				allow = ZA_AHEAD;
			if (c->active && !c->failed && !c->busy && c->ahead < allow &&
			    (k == NULL || c->ahead < k->ahead))
				k = c;
		}
		if (k == NULL) {
			plat_mutex_unlock(&za_lock);
			plat_signal_wait(&za_wake, 100000);
			continue;
		}
		int obb = k->obb, wbits = k->wbits;
		uint64_t pos = k->next_pos, hint = k->hint;
		uint32_t gen = k->gen;
		k->busy = 1;
		plat_mutex_unlock(&za_lock);

		uint64_t t0 = plat_time_us();
		uint8_t *comp = NULL, *out = NULL;
		uint32_t comp_len = 0, out_len = 0;
		int ok = za_unpack(&h, obb, pos, wbits, &hint, &comp, &comp_len, &out, &out_len);
		uint64_t dt = plat_time_us() - t0;

		plat_mutex_lock(&za_lock);
		k->busy = 0;
		if (k->gen == gen)
			k->hint = hint;
		if (k->gen != gen) {
			plat_mutex_unlock(&za_lock);
			free(comp);
			free(out);
			st_helper_stale++;
			continue;
		}
		if (!ok) {
			k->failed = 1;
			plat_mutex_unlock(&za_lock);
			st_helper_fail++;
			continue;
		}
		za_chunk_t *c = chunk_find(obb, pos);
		if (c != NULL)
			chunk_remove(c);
		c = chunk_slot(comp_len + out_len);
		if (c == NULL) {
			k->failed = 1;
			plat_mutex_unlock(&za_lock);
			free(comp);
			free(out);
			continue;
		}
		c->used = 1;
		c->cursor = (int8_t)(k - za_cursors);
		c->gen = gen;
		c->obb = (uint8_t)obb;
		c->pos = pos;
		c->comp = comp;
		c->comp_len = comp_len;
		c->out = out;
		c->out_len = out_len;
		c->stamp = ++za_clock;
		za_ready_bytes += comp_len + out_len;
		k->next_pos = pos + comp_len;
		k->ahead += out_len;
		st_helper_chunks++;
		st_helper_bytes += out_len;
		st_helper_us += dt;
		plat_mutex_unlock(&za_lock);
	}
}

/* ---- deflate (the game's saves) ---- */

int je_deflate(z_streamp strm, int flush) {
	uInt in = strm->avail_in;
	uint32_t n = ++g_io.deflate_calls;
	int r;
	if ((n & 15) == 0) {
		uint64_t t0 = plat_time_us();
		r = deflate(strm, flush);
		g_io.deflate_us += (plat_time_us() - t0) * 16;
	} else {
		r = deflate(strm, flush);
	}
	g_io.deflate_in += in - strm->avail_in;
	return r;
}

int je_deflateInit_(z_streamp strm, int level, const char *version, int stream_size) {
	return deflateInit_(strm, za_save_level >= -1 ? za_save_level : level, version, stream_size);
}

int je_deflateInit2_(z_streamp strm, int level, int method, int window_bits, int mem_level,
                     int strategy, const char *version, int stream_size) {
	return deflateInit2_(strm, za_save_level >= -1 ? za_save_level : level, method, window_bits, mem_level,
	                     strategy, version, stream_size);
}

/* ---- set up and report ---- */

void zahead_init(void) {
	za_level = cfg_get_int("InflateAhead", 1);
	if (za_level < 0 || za_level > 2)
		za_level = 2;
	za_save_level = cfg_get_int("SaveCompression", 1);
	if (za_save_level < -1 || za_save_level > 9)
		za_save_level = 1;
	if (za_level != 0 && plat_mutex_init(&za_lock, "je_zahead") == 0)
		za_ok = 1;
	else
		za_level = 0;
	for (int i = 0; i < ZA_CURSORS; i++)
		za_cursors[i].hint = ~(uint64_t)0;
	if (za_level >= 2 && (plat_signal_init(&za_wake, "je_zahead") != 0 ||
	                      plat_thread_start("je_zahead", za_thread, NULL, 0x8000, 0) != 0))
		za_level = 1;
	log_printf("[zlib] inflate ahead %d (%s), saves compressed at level %d%s", za_level,
	           za_level == 2 ? "big pieces, and the next OBB chunks unpacked on a helper core" :
	           za_level == 1 ? "big pieces" : "off: the game's pieces",
	           za_save_level == -1 ? 6 : za_save_level, za_save_level == -1 ? " (the game's)" : "");
}

static uint32_t rp_served, rp_fills, rp_passed, rp_hits, rp_misses, rp_wrong, rp_regrets;
static uint32_t rp_partial, rp_not_obb, rp_untracked;
static uint32_t rp_helper_chunks, rp_helper_fail, rp_dropped;
static uint64_t rp_served_bytes, rp_hit_bytes, rp_helper_bytes, rp_helper_us;

int zahead_follows_obb(void) {
	return za_ok && za_level >= 2;
}

int zahead_report(char *out, int size) {
	if (za_level == 0 || size <= 1)
		return 0;
	uint32_t served = st_served - rp_served, fills = st_fills - rp_fills, passed = st_passed - rp_passed;
	uint32_t hits = st_hits - rp_hits, misses = st_misses - rp_misses, wrong = st_wrong - rp_wrong;
	uint32_t regrets = st_regrets - rp_regrets, hchunks = st_helper_chunks - rp_helper_chunks;
	uint32_t hfail = st_helper_fail - rp_helper_fail, dropped = st_dropped - rp_dropped;
	uint32_t partial = st_partial - rp_partial, not_obb = st_not_obb - rp_not_obb;
	uint32_t untracked = st_untracked - rp_untracked;
	rp_partial = st_partial; rp_not_obb = st_not_obb; rp_untracked = st_untracked;
	uint64_t served_b = st_served_bytes - rp_served_bytes, hit_b = st_hit_bytes - rp_hit_bytes;
	uint64_t helper_b = st_helper_bytes - rp_helper_bytes, helper_us = st_helper_us - rp_helper_us;
	rp_served = st_served; rp_fills = st_fills; rp_passed = st_passed; rp_hits = st_hits;
	rp_misses = st_misses; rp_wrong = st_wrong; rp_regrets = st_regrets;
	rp_helper_chunks = st_helper_chunks; rp_helper_fail = st_helper_fail; rp_dropped = st_dropped;
	rp_served_bytes = st_served_bytes; rp_hit_bytes = st_hit_bytes;
	rp_helper_bytes = st_helper_bytes; rp_helper_us = st_helper_us;
	if (served == 0 && fills == 0 && passed == 0 && hits == 0 && hchunks == 0)
		return 0;
	int n = snprintf(out, size, " | inflate ahead: %u reads served from memory (%u KB), %u zlib fills, %u passed on",
	                 served, (unsigned)(served_b >> 10), fills, passed);
	if (untracked != 0 && n < size)
		n += snprintf(out + n, size - n, ", %u streams not followed (table full)", untracked);
	if (za_level >= 2 && n < size)
		n += snprintf(out + n, size - n,
		              "; helper unpacked %u chunks (%u KB in %u ms, %u guesses wrong), the game took %u ready (%u KB), unpacked %u itself (%u corrected, %u not from the OBB, %u only partly read), %u ready ones differed, %u dropped unused",
		              hchunks, (unsigned)(helper_b >> 10), (unsigned)(helper_us / 1000), hfail, hits,
		              (unsigned)(hit_b >> 10), misses, regrets, not_obb, partial, wrong, dropped);
	return n < size ? n : size - 1;
}
