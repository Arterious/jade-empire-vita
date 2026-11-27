#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "log.h"
#include "plat.h"
#include "sndcache.h"
#include "usercfg.h"

#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "third_party/stb_vorbis.c"   /* nothings/stb 6b5799b, public domain */

#define SC_SUFFIX      ".jepcm.wav"
#define SC_MAX_OGG     (256 * 1024)    /* larger files (music, speech) stay Ogg */
#define SC_HASH        1024
#define SC_HANDLES     96
#define SC_QUEUE       128
#define SC_NAME        160

typedef struct sc_entry {
	struct sc_entry *next;      /* hash chain */
	struct sc_entry *lru_prev, *lru_next;
	char name[SC_NAME];
	uint32_t hash;
	volatile int state;         /* SC_* */
	uint8_t *wav;
	uint32_t wav_size;
	int refs;                   /* open handles */
} sc_entry_t;

enum { SC_QUEUED = 0, SC_READY, SC_SKIPPED, SC_SEEN, SC_EVICTED };  /* skipped: not a small Ogg file, for good */

typedef struct {
	sc_entry_t *e;              /* NULL: free slot */
	uint32_t pos;
} sc_handle_t;

typedef uint32_t (*open_cb_t)(const char *name, uintptr_t *handle);
typedef void (*close_cb_t)(uintptr_t handle);
typedef int32_t (*seek_cb_t)(uintptr_t handle, int32_t offset, uint32_t type);
typedef uint32_t (*read_cb_t)(uintptr_t handle, void *buf, uint32_t bytes);

static open_cb_t game_open;
static close_cb_t game_close;
static seek_cb_t game_seek;
static read_cb_t game_read;
static void (*real_set_file_callbacks)(open_cb_t, close_cb_t, seek_cb_t, read_cb_t);

static int sc_on;
static int sc_second_use;
static uint32_t sc_budget;
static int sc_can_trim;
static plat_mutex_t sc_lock;
static sc_entry_t *sc_table[SC_HASH];
static sc_entry_t sc_lru;                       /* ready entries, most recent first */
static sc_handle_t sc_handles[SC_HANDLES];
static sc_entry_t *sc_queue[SC_QUEUE];
static volatile uint32_t sc_q_head, sc_q_tail;  /* written by the game thread / the decoder */
static uint32_t sc_bytes;                       /* WAV bytes held */

/* Counters (totals); read by sndcache_report. */
static uint32_t st_played_pcm, st_ogg_opens, st_decoded, st_skipped, st_evicted, st_pcm_refused, st_decode_ms;
static uint32_t rp_played_pcm, rp_ogg_opens, rp_decoded, rp_decode_ms, rp_refused;

static uint32_t sc_hash_name(const char *s) {
	uint32_t h = 2166136261u;
	for (; *s; s++)
		h = (h ^ (uint8_t)*s) * 16777619u;
	return h;
}

static sc_entry_t *sc_find(const char *name, uint32_t h) {
	for (sc_entry_t *e = sc_table[h & (SC_HASH - 1)]; e; e = e->next)
		if (e->hash == h && strcmp(e->name, name) == 0)
			return e;
	return NULL;
}

static void lru_unlink(sc_entry_t *e) {
	if (e->lru_prev) {
		e->lru_prev->lru_next = e->lru_next;
		e->lru_next->lru_prev = e->lru_prev;
		e->lru_prev = e->lru_next = NULL;
	}
}

static void lru_front(sc_entry_t *e) {
	lru_unlink(e);
	e->lru_next = sc_lru.lru_next;
	e->lru_prev = &sc_lru;
	sc_lru.lru_next->lru_prev = e;
	sc_lru.lru_next = e;
}

/* ---- the file callbacks Miles uses ---- */

static int is_ours(uintptr_t handle) {
	return handle >= (uintptr_t)&sc_handles[0] && handle < (uintptr_t)&sc_handles[SC_HANDLES];
}

static uint32_t sc_open_cb(const char *name, uintptr_t *handle) {
	size_t n = name ? strlen(name) : 0;
	size_t sl = sizeof(SC_SUFFIX) - 1;
	if (n > sl && n - sl < SC_NAME && strcmp(name + n - sl, SC_SUFFIX) == 0) {
		char orig[SC_NAME];
		memcpy(orig, name, n - sl);
		orig[n - sl] = '\0';
		uint32_t h = sc_hash_name(orig);
		uint32_t ok = 0;
		plat_mutex_lock(&sc_lock);
		sc_entry_t *e = sc_find(orig, h);
		if (e && e->state == SC_READY) {
			for (int i = 0; i < SC_HANDLES; i++) {
				if (sc_handles[i].e == NULL) {
					sc_handles[i].e = e;
					sc_handles[i].pos = 0;
					e->refs++;
					*handle = (uintptr_t)&sc_handles[i];
					ok = 1;
					break;
				}
			}
		}
		plat_mutex_unlock(&sc_lock);
		return ok;
	}
	return game_open(name, handle);
}

static void sc_close_cb(uintptr_t handle) {
	if (!is_ours(handle)) {
		game_close(handle);
		return;
	}
	plat_mutex_lock(&sc_lock);
	sc_handle_t *hd = (sc_handle_t *)handle;
	if (hd->e) {
		hd->e->refs--;
		hd->e = NULL;
	}
	plat_mutex_unlock(&sc_lock);
}

static int32_t sc_seek_cb(uintptr_t handle, int32_t offset, uint32_t type) {
	if (!is_ours(handle))
		return game_seek(handle, offset, type);
	sc_handle_t *hd = (sc_handle_t *)handle;
	if (!hd->e)
		return -1;
	int64_t pos = type == 0 ? offset : type == 1 ? (int64_t)hd->pos + offset : (int64_t)hd->e->wav_size + offset;
	if (pos < 0)
		pos = 0;
	if (pos > hd->e->wav_size)
		pos = hd->e->wav_size;
	hd->pos = (uint32_t)pos;
	return (int32_t)hd->pos;
}

static uint32_t sc_read_cb(uintptr_t handle, void *buf, uint32_t bytes) {
	if (!is_ours(handle))
		return game_read(handle, buf, bytes);
	sc_handle_t *hd = (sc_handle_t *)handle;
	if (!hd->e)
		return 0;
	uint32_t left = hd->e->wav_size - hd->pos;
	if (bytes > left)
		bytes = left;
	memcpy(buf, hd->e->wav + hd->pos, bytes);
	hd->pos += bytes;
	return bytes;
}

static void hook_set_file_callbacks(open_cb_t o, close_cb_t c, seek_cb_t s, read_cb_t r) {
	if (o && c && s && r) {
		game_open = o;
		game_close = c;
		game_seek = s;
		game_read = r;
		real_set_file_callbacks(sc_open_cb, sc_close_cb, sc_seek_cb, sc_read_cb);
		log_printf("[sound] Miles file callbacks wrapped: sound effects can play from memory");
		return;
	}
	real_set_file_callbacks(o, c, s, r);
}

/* ---- decoding (the je_sndpcm thread) ---- */

static void write_wav_header(uint8_t *w, int frames, int channels, int rate) {
	uint32_t data = (uint32_t)frames * (uint32_t)channels * 2;
	uint32_t v;
	memcpy(w, "RIFF", 4);
	v = 36 + data;
	memcpy(w + 4, &v, 4);
	memcpy(w + 8, "WAVEfmt ", 8);
	v = 16;
	memcpy(w + 16, &v, 4);
	uint16_t s16 = 1;                                  /* PCM */
	memcpy(w + 20, &s16, 2);
	s16 = (uint16_t)channels;
	memcpy(w + 22, &s16, 2);
	v = (uint32_t)rate;
	memcpy(w + 24, &v, 4);
	v = (uint32_t)rate * (uint32_t)channels * 2;
	memcpy(w + 28, &v, 4);
	s16 = (uint16_t)(channels * 2);
	memcpy(w + 32, &s16, 2);
	s16 = 16;
	memcpy(w + 34, &s16, 2);
	memcpy(w + 36, "data", 4);
	memcpy(w + 40, &data, 4);
	}

static uint8_t *decode_wav(const uint8_t *ogg, int size, uint32_t budget, uint32_t *wav_size) {
	stb_vorbis *decoder = stb_vorbis_open_memory(ogg, size, NULL, NULL);
	if (!decoder)
		return NULL;
	stb_vorbis_info info = stb_vorbis_get_info(decoder);
	unsigned frames = stb_vorbis_stream_length_in_samples(decoder);
	uint64_t bytes = 44 + (uint64_t)frames * info.channels * 2;
	uint8_t *wav = NULL;
	if (frames && info.channels >= 1 && info.channels <= 2 && info.sample_rate >= 4000 &&
	    info.sample_rate <= 48000 && bytes <= budget && stb_vorbis_seek_start(decoder)) {
		wav = malloc((size_t)bytes);
		if (wav && stb_vorbis_get_samples_short_interleaved(decoder, info.channels,
		        (short *)(wav + 44), frames * info.channels) != (int)frames) {
			free(wav);
			wav = NULL;
		}
		if (wav) {
			write_wav_header(wav, frames, info.channels, info.sample_rate);
			*wav_size = (uint32_t)bytes;
		}
	}
	stb_vorbis_close(decoder);
	return wav;
}

/* Room for `need` more bytes: the least recently used images nobody has
 * open are dropped (they are decoded again when they come back). */
static int make_room(uint32_t need) {
	while ((uint64_t)sc_bytes + need > sc_budget) {
		sc_entry_t *victim = NULL;
		for (sc_entry_t *e = sc_lru.lru_prev; e != &sc_lru; e = e->lru_prev) {
			if (e->refs == 0) {
				victim = e;
				break;
			}
		}
		if (!victim)
			return 0;
		lru_unlink(victim);
		sc_bytes -= victim->wav_size;
		free(victim->wav);
		victim->wav = NULL;
		victim->wav_size = 0;
		victim->state = sc_second_use ? SC_SEEN : SC_EVICTED;     /* decoded again when it is opened next */
		st_evicted++;
	}
	return 1;
}

/* Evict idle images under the same lock used by Miles to pin open streams. */
uint32_t sndcache_trim_pressure(void) {
	if (!__atomic_load_n(&sc_can_trim, __ATOMIC_ACQUIRE))
		return 0;
	plat_mutex_lock(&sc_lock);
	uint32_t before = sc_bytes;
	if (sc_budget > (8u << 20))
		sc_budget = 8u << 20;
	make_room(sc_budget); /* target zero resident bytes, except pinned images */
	uint32_t freed = before - sc_bytes;
	plat_mutex_unlock(&sc_lock);
	return freed;
}

static void note_skip(const sc_entry_t *e, const char *why, int32_t size) {
	static int logged;
	if (logged < 16) {
		logged++;
		log_printf("[sound] %s kept as Ogg: %s (%d bytes)", e->name, why, (int)size);
	}
}

static void decode_one(sc_entry_t *e) {
	uintptr_t h = 0;
	if (!game_open || !game_open(e->name, &h)) {
		e->state = SC_SKIPPED;
		st_skipped++;
		note_skip(e, "could not be opened", -1);
		return;
	}
	int32_t size = game_seek(h, 0, 2);
	game_seek(h, 0, 0);
	uint8_t *ogg = NULL;
	if (size > 4 && size <= SC_MAX_OGG && (ogg = malloc((size_t)size)) != NULL) {
		if (game_read(h, ogg, (uint32_t)size) != (uint32_t)size || memcmp(ogg, "OggS", 4) != 0) {
			free(ogg);
			ogg = NULL;
		}
	}
	game_close(h);
	if (!ogg) {
		e->state = SC_SKIPPED;
		st_skipped++;
		note_skip(e, size > SC_MAX_OGG ? "too large" : "not an Ogg file or not read", size);
		return;
	}
	uint64_t t0 = plat_time_us();
	plat_mutex_lock(&sc_lock);
	uint32_t budget = sc_budget;
	plat_mutex_unlock(&sc_lock);
	uint32_t wav_size = 0;
	uint8_t *wav = decode_wav(ogg, size, budget, &wav_size);
	free(ogg);
	st_decode_ms += (uint32_t)((plat_time_us() - t0) / 1000);
	if (!wav) {
		e->state = SC_SKIPPED;
		st_skipped++;
		note_skip(e, "did not decode", size);
		return;
	}
	plat_mutex_lock(&sc_lock);
	if (!make_room(wav_size)) {
		plat_mutex_unlock(&sc_lock);
		free(wav);
		e->state = SC_SKIPPED;
		st_skipped++;
		return;
	}
	e->wav = wav;
	e->wav_size = wav_size;
	sc_bytes += wav_size;
	lru_front(e);
	__sync_synchronize();
	e->state = SC_READY;
	plat_mutex_unlock(&sc_lock);
	st_decoded++;
}

static void sc_thread(void *arg) {
	(void)arg;
	for (;;) {
		if (sc_q_tail == sc_q_head) {
			plat_sleep_us(20000);
			continue;
		}
		sc_entry_t *e = sc_queue[sc_q_tail % SC_QUEUE];
		__sync_synchronize();
		sc_q_tail++;
		decode_one(e);
	}
}

/* ---- the game side ---- */

static int ends_with_ogg(const char *s) {
	size_t n = strlen(s);
	return n > 4 && strcasecmp(s + n - 4, ".ogg") == 0;
}

int sndcache_stream_name(const char *filename, char *out, int size) {
	if (!sc_on || !game_open || !filename || !ends_with_ogg(filename) || strlen(filename) >= SC_NAME)
		return 0;
	uint32_t h = sc_hash_name(filename);
	int ready = 0;
	plat_mutex_lock(&sc_lock);
	sc_entry_t *e = sc_find(filename, h);
	if (e && e->state == SC_READY) {
		lru_front(e);
		ready = 1;
	} else if (!e || e->state == SC_SEEN || e->state == SC_EVICTED) {
		int defer = sc_second_use && (!e || e->state == SC_SEEN);
		if (!e) {
			e = calloc(1, sizeof(*e));
			if (e) {
				strcpy(e->name, filename);
				e->hash = h;
				e->next = sc_table[h & (SC_HASH - 1)];
				sc_table[h & (SC_HASH - 1)] = e;
			}
		}
		if (e) {
			if (defer) {
				e->state = SC_EVICTED;
			} else if (sc_q_head - sc_q_tail < SC_QUEUE) {
				e->state = SC_QUEUED;
				sc_queue[sc_q_head % SC_QUEUE] = e;
				__sync_synchronize();
				sc_q_head++;
			} else {
				e->state = SC_EVICTED;      /* queue full: next time */
			}
		}
	}
	plat_mutex_unlock(&sc_lock);
	if (!ready) {
		st_ogg_opens++;
		return 0;
	}
	snprintf(out, size, "%s%s", filename, SC_SUFFIX);
	return 1;
}

void sndcache_opened(int played_pcm) {
	if (played_pcm)
		st_played_pcm++;
	else
		st_pcm_refused++;
}

void sndcache_install(so_module_t *core) {
	sc_second_use = cfg_get_int("SoundCacheSecondUse", 0) != 0;
	log_printf("[sound] queue PCM decode on use %d", sc_second_use ? 2 : 1);
	sc_on = cfg_get_int("SoundCache", 1) != 0;
	if (!sc_on)
		return;
	int mb = cfg_get_int("SoundCacheMB", 16);
	if (mb < 4)
		mb = 4;
	if (mb > 64)
		mb = 64;
	sc_budget = (uint32_t)mb << 20;
	sc_lru.lru_next = sc_lru.lru_prev = &sc_lru;
	real_set_file_callbacks = so_symbol(core, "AIL_set_file_callbacks");
	if (real_set_file_callbacks == NULL || plat_mutex_init(&sc_lock, "je_sndpcm") != 0) {
		sc_on = 0;
		return;
	}
	int slots = so_patch_import(core, "AIL_set_file_callbacks", (void *)hook_set_file_callbacks);
	if (slots == 0 || plat_thread_start("je_sndpcm", sc_thread, NULL, 0x20000, 0) < 0) {
		sc_on = 0;
		log_printf("[patch] sound effects from memory: off (%d call slots)", slots);
		return;
	}
	__atomic_store_n(&sc_can_trim, 1, __ATOMIC_RELEASE);
	log_printf("[patch] sound effects from memory: Ogg files up to %d KB decoded once into PCM, %d MB for them (%d call slots)",
	           SC_MAX_OGG / 1024, mb, slots);
}

int sndcache_report(char *out, int size) {
	if (!sc_on)
		return 0;
	uint32_t played = st_played_pcm - rp_played_pcm, ogg = st_ogg_opens - rp_ogg_opens;
	uint32_t dec = st_decoded - rp_decoded, ms = st_decode_ms - rp_decode_ms, refused = st_pcm_refused - rp_refused;
	rp_played_pcm = st_played_pcm;
	rp_ogg_opens = st_ogg_opens;
	rp_decoded = st_decoded;
	rp_decode_ms = st_decode_ms;
	rp_refused = st_pcm_refused;
	return snprintf(out, size, " | sound effects: %u from memory, %u as Ogg (%u refused as PCM); %u decoded in %u ms "
	                "(%u KB held, %u total, %u skipped, %u dropped for room)",
	                played, ogg, refused, dec, ms, sc_bytes >> 10, st_decoded, st_skipped, st_evicted);
}
