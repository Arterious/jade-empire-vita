#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <psp2/gxm.h>

#include "gamepatch.h"
#include "glthread.h"
#include "input.h"
#include "log.h"
#include "pacing.h"
#include "pf.h"
#include "sndcache.h"
#include "guicache.h"
#include "vbgpu.h"
#include "plat.h"
#include "prof.h"
#include "so_util.h"
#include "usercfg.h"
#include "vitagl_je.h"

/* {symbol, where its address goes, our hook (NULL: only looked up)} */
typedef struct {
	const char *name;
	void **real;
	void *hook;
} gp_hook_t;

#define NUM_OF(a) (sizeof(a) / sizeof((a)[0]))

/* In a hook: the game code that called it (pf_caller sees through the
 * profiler's thunks). */
#define GAME_CALLER() ((uintptr_t)pf_caller(__builtin_return_address(0)))

#define SKIN_CALLS_LOGGED 3     /* skinning calls logged */
#define SKIN_LOCKS_KEPT 4       /* pool locks remembered before each */

typedef struct {
	unsigned long pool, offset, size, flags;   /* LockPool's arguments */
	void *result;                              /* the locked memory */
} skin_lock_t;

static void *(*real_lock_pool)(unsigned long pool, unsigned long offset, unsigned long size, unsigned long flags);
static void *(*real_begin_skinning)(void);
static void (*real_end_skinning)(void);
static const float *skin_bones;            /* g_vbones: the bone matrices */
static const uint8_t *skin_big_palette;    /* VertexProgram::cm_bScreenSpaceShaders */

static int skin_calls;                     /* skinning calls so far */
static int skin_pool_locks;                /* pool locks since the last call logged */
static skin_lock_t skin_locks[SKIN_LOCKS_KEPT];   /* the last ones (a ring) */
static void *skin_output;                  /* what BeginSoftwareSkinning returned */

static void *hook_lock_pool(unsigned long pool, unsigned long offset, unsigned long size, unsigned long flags) {
	void *p = real_lock_pool(pool, offset, size, flags);

	if (skin_calls < SKIN_CALLS_LOGGED) {
		skin_lock_t *l = &skin_locks[skin_pool_locks++ & (SKIN_LOCKS_KEPT - 1)];
		l->pool = pool;
		l->offset = offset;
		l->size = size;
		l->flags = flags;
		l->result = p;
	}
	return p;
}

static void *hook_begin_skinning(void) {
	skin_output = real_begin_skinning();
	return skin_output;
}

/* "[skin]   label: v0 v1 ...": n floats, as many as fit in the line. */
static void skin_floats(const char *label, const float *v, int n) {
	char buf[400];
	const char *sep = "";
	int len = 0, i = 0;

	do {
		len += snprintf(buf + len, sizeof(buf) - len, "%s%g", sep, v[i]);
		i++;
		sep = " ";
	} while (len <= 379 && i < n);
	log_printf("[skin]   %s: %s", label, buf);
}

static void skin_floats_or_null(const char *label, const float *v, int n) {
	if (v != NULL)
		skin_floats(label, v, n);
	else
		log_printf("[skin]   %s: (null)", label);
}

static void hook_end_skinning(void) {
	if (skin_calls < SKIN_CALLS_LOGGED) {
		log_printf("[skin] software skinning call %d: output %p, big bone palette %d, %d pool locks since the last one",
		           skin_calls + 1, skin_output, skin_big_palette != NULL ? *skin_big_palette : -1, skin_pool_locks);
		int locks = skin_pool_locks;
		if (locks > 0) {
			int shown = locks < SKIN_LOCKS_KEPT ? locks : SKIN_LOCKS_KEPT;
			for (int i = 0; i < shown; i++) {
				const skin_lock_t *l = &skin_locks[(skin_pool_locks - shown + i) & (SKIN_LOCKS_KEPT - 1)];
				log_printf("[skin]   lock pool %lu offset %lu size %lu flags 0x%lx -> %p",
				           l->pool, l->offset, l->size, l->flags, l->result);
			}
			if (locks != 1) {

				const skin_lock_t *src = &skin_locks[(skin_pool_locks - 2) & (SKIN_LOCKS_KEPT - 1)];
				const skin_lock_t *wts = &skin_locks[(skin_pool_locks - 1) & (SKIN_LOCKS_KEPT - 1)];
				skin_floats_or_null("source vertex 0 (pos, normal)", src->result, 6);
				skin_floats_or_null("source vertex 1",
				                    src->result != NULL ? (const float *)src->result + 6 : NULL, 6);
				if (wts->result != NULL) {
					for (int v = 0; v < 2; v++) {
						const uint8_t *vtx = (const uint8_t *)wts->result + v * 32;
						const float *w = (const float *)vtx;
						const int16_t *bone = (const int16_t *)(vtx + 16);
						log_printf("[skin]   weights vertex %d: %g %g %g (%g) bones %d %d %d",
						           v, w[0], w[1], w[2], w[3], bone[0], bone[1], bone[2]);
					}
				}
			}
		}
		skin_floats_or_null("output vertex 0 before the draw", skin_output, 6);
		skin_floats_or_null("output vertex 1", skin_output != NULL ? (const float *)skin_output + 6 : NULL, 6);
		if (skin_bones != NULL) {
			skin_floats("bone registers 0..2", skin_bones, 12);
			skin_floats("bone registers 3..5", skin_bones + 12, 12);
		}
		skin_pool_locks = 0;
	}
	skin_calls++;
	real_end_skinning();
}

static void (*real_app_update)(void *app, int arg);
static void (*real_gui_draw)(void *gui, float dt);
static void (*real_sound_update)(void *sound, void *camera, int arg);
static void (*real_sleep)(unsigned ms);
static void (*real_scene_render)(void *scene);
static void (*real_scene_render_stage)(void *scene, int stage);
static void (*real_scene_render_shadows)(void *scene);
static void (*real_render_grass)(void *bin, const void *eye, void *scene);

/* CAppBase::Update: game logic */
static void hook_app_update(void *app, int arg) {
	uint8_t phase = g_phase;
	g_phase = PH_LOGIC;
	real_app_update(app, arg);
	g_phase = phase;
}

/* CGuiManager::Draw (every other frame with GuiEvery=2: guicache.c) */
static void hook_gui_draw(void *gui, float dt) {
	uint8_t phase = g_phase;
	g_phase = PH_GUI;
	guicache_draw(real_gui_draw, gui, dt);
	g_phase = phase;
}

/* CExoSound::Update */
static void hook_sound_update(void *sound, void *camera, int arg) {
	uint8_t phase = g_phase;
	g_phase = PH_SOUND;
	real_sound_update(sound, camera, arg);
	g_phase = phase;
}

#define SLEEP_SITES 8
#define SLEEP_SKIP_A 0x3650aa      /* return addresses of the two calls */
#define SLEEP_SKIP_B 0x36512e
typedef struct {
	uint32_t site;          /* return address in libJadeEmpireCore */
	uint32_t calls;
	uint32_t ms;            /* asked for */
} sleep_site_t;
static uintptr_t sleep_core_base, sleep_core_end;
static int sleep_skip_loading = 1;
static sleep_site_t sleep_sites[SLEEP_SITES];   /* game thread only */
static volatile uint32_t sleeps_skipped, sleeps_skipped_ms;

static void sleep_note(uint32_t site, unsigned ms) {
	sleep_site_t *free_slot = NULL, *least = NULL;
	for (int i = 0; i < SLEEP_SITES; i++) {
		sleep_site_t *e = &sleep_sites[i];
		if (e->calls != 0 && e->site == site) {
			e->calls++;
			e->ms += ms;
			return;
		}
		if (e->calls == 0) {
			if (free_slot == NULL)
				free_slot = e;
		} else if (least == NULL || e->ms < least->ms) {
			least = e;
		}
	}
	sleep_site_t *e = free_slot != NULL ? free_slot : least;
	if (e == NULL || (free_slot == NULL && e->ms > ms))
		return;
	e->site = site;
	e->calls = 1;
	e->ms = ms;
}

static void hook_sleep(unsigned ms) {
	uintptr_t ra = (uintptr_t)__builtin_return_address(0) & ~(uintptr_t)1;
	uint32_t site = ra >= sleep_core_base && ra < sleep_core_end ? (uint32_t)(ra - sleep_core_base) : 0;
	int phase = prof_phase_set(PH_SLEEP);
	if (phase >= 0) {
		if (sleep_skip_loading && (site == SLEEP_SKIP_A || site == SLEEP_SKIP_B)) {
			sleeps_skipped++;
			sleeps_skipped_ms += ms;
			g_phase = (uint8_t)phase;
			return;
		}
		if (ms != 0)
			sleep_note(site, ms);
	}
	real_sleep(ms);
	if (phase >= 0)
		g_phase = (uint8_t)phase;
}

static uint32_t speed_prev_skipped, speed_prev_skipped_ms;

static int sleep_report(char *out, int size) {
	int n = 0;
	uint32_t skipped = sleeps_skipped - speed_prev_skipped;
	uint32_t skipped_ms = sleeps_skipped_ms - speed_prev_skipped_ms;
	speed_prev_skipped += skipped;
	speed_prev_skipped_ms += skipped_ms;
	if (skipped != 0 && n < size)
		n += snprintf(out + n, size - n, " | area load sleeps skipped: %u (%u ms)", skipped, skipped_ms);
	int listed = 0;
	for (int i = 0; i < SLEEP_SITES; i++) {
		sleep_site_t *e = &sleep_sites[i];
		if (e->calls != 0 && e->ms >= 50 && n < size) {
			n += snprintf(out + n, size - n, "%s0x%x %u ms in %u", listed ? ", " : " | game thread sleeps: ",
			              e->site, e->ms, e->calls);
			listed++;
		}
		e->calls = 0;
		e->ms = 0;
	}
	return n < size ? n : size - 1;
}

/* Scene::Render */
static void hook_scene_render(void *scene) {
	uint8_t phase = g_phase;
	g_phase = PH_RENDER;
	real_scene_render(scene);
	g_phase = phase;
}

/* Scene::RenderStage */
static void hook_scene_render_stage(void *scene, int stage) {
	uint8_t phase = g_phase;
	g_phase = PH_RENDER;
	real_scene_render_stage(scene, stage);
	g_phase = phase;
}

/* Scene::RenderShadows */
static void hook_scene_render_shadows(void *scene) {
	uint8_t phase = g_phase;
	g_phase = PH_SHADOW;
	real_scene_render_shadows(scene);
	g_phase = phase;
}

static float *grass_near_sq;            /* CAurTriangleBin::m_fNearRadiusSquared */
static float grass_wind_sq = -1.0f;     /* wind distance squared; < 0: the game's */
static int grass_wind_every = 1;
static void (*real_grass_wind)(void *bin, void *scene);

/* CAurTriangleBin::RenderGrassPolys: g_grass_gl tells the GL wrappers
 * that their calls are for the grass. */
static void hook_render_grass(void *bin, const void *eye, void *scene) {
	uint8_t phase = g_phase;
	g_phase = PH_GRASS;
	g_grass_gl++;
	if (grass_wind_sq >= 0.0f && grass_near_sq != NULL) {
		float near_sq = *grass_near_sq;
		*grass_near_sq = grass_wind_sq;
		real_render_grass(bin, eye, scene);
		*grass_near_sq = near_sq;
	} else {
		real_render_grass(bin, eye, scene);
	}
	g_grass_gl--;
	g_phase = phase;
}

/* CAurTriangleBin::UpdateGrassForWind */
static void hook_grass_wind(void *bin, void *scene) {
	if (grass_wind_every > 1) {
		uint32_t turn = ((uint32_t)(uintptr_t)bin * 2654435761u) >> 24;   /* the bin's turn */
		if ((prof_frame_count() + turn) % (uint32_t)grass_wind_every != 0)
			return;
	}
	uint8_t phase = g_phase;
	g_phase = PH_WIND;
	real_grass_wind(bin, scene);
	g_phase = phase;
}

#define EMITTER_BIRTHRATE 0xa4

static float particle_scale = 1.0f;
static void (*real_fountain_update)(void *emitter, float dt);
static void (*real_explosion_update)(void *emitter, float dt);
static void (*real_emitter_prerender)(void *emitter, void *scene, float dt);
static void (*real_emitter_render)(void *emitter);

static void emitter_update(void (*real)(void *, float), void *emitter, float dt) {
	uint8_t phase = g_phase;
	g_phase = PH_PARTICLES;
	if (particle_scale != 1.0f) {
		float *birthrate = (float *)((uint8_t *)emitter + EMITTER_BIRTHRATE);
		float game = *birthrate;
		*birthrate = game * particle_scale;
		real(emitter, dt);
		*birthrate = game;
	} else {
		real(emitter, dt);
	}
	g_phase = phase;
}

/* FountainEmitter::Update: steady effects (fire, smoke, orbs) */
static void hook_fountain_update(void *emitter, float dt) {
	emitter_update(real_fountain_update, emitter, dt);
}

/* ExplosionEmitter::Update: bursts (hits, sparks) */
static void hook_explosion_update(void *emitter, float dt) {
	emitter_update(real_explosion_update, emitter, dt);
}

/* PartEmitter::DoPreRendering: moves the particles (and calls Update) */
static void hook_emitter_prerender(void *emitter, void *scene, float dt) {
	uint8_t phase = g_phase;
	g_phase = PH_PARTICLES;
	real_emitter_prerender(emitter, scene, dt);
	g_phase = phase;
}

/* PartEmitter::RenderFunc: builds and draws the particles */
static void hook_emitter_render(void *emitter) {
	uint8_t phase = g_phase;
	g_phase = PH_PARTICLES;
	g_particles_gl++;
	real_emitter_render(emitter);
	g_particles_gl--;
	g_phase = phase;
}

typedef uint32_t (*gp_fn10_t)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                              uint32_t, uint32_t);
#define PART_HOOK(nm, part)                                                                                   \
	static gp_fn10_t real_##nm;                                                                               \
	static uint32_t hook_##nm(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f,         \
	                          uint32_t g, uint32_t h, uint32_t i, uint32_t j) {                               \
		int in = prof_part_enter(part);                                                                       \
		uint32_t r = real_##nm(a, b, c, d, e, f, g, h, i, j);                                                 \
		prof_part_leave(part, in);                                                                            \
		return r;                                                                                             \
	}
PART_HOOK(part_animate, PART_ANIMATE)
PART_HOOK(part_cloth, PART_CLOTH)
PART_HOOK(part_objects, PART_OBJECTS)
PART_HOOK(part_ai, PART_AI)
PART_HOOK(part_combat, PART_COMBAT)
PART_HOOK(part_gob_render, PART_GOB_RENDER)
PART_HOOK(part_static, PART_STATIC)
PART_HOOK(part_dip, PART_D3D_DRAW)
PART_HOOK(part_dp, PART_D3D_DRAW)
PART_HOOK(part_dipup, PART_D3D_DRAW)
PART_HOOK(part_dpup, PART_D3D_DRAW)
PART_HOOK(part_sync_state, PART_SYNC_STATE)
PART_HOOK(part_sync_shaders, PART_SYNC_SHADERS)
PART_HOOK(part_arrays, PART_ARRAYS)

static const gp_hook_t phase_hooks[] = {
	{ "_ZN5Scene7AnimateEfb", (void **)&real_part_animate, (void *)hook_part_animate },
	{ "_ZN9PartCloth17AnimateFromBucketEf", (void **)&real_part_cloth, (void *)hook_part_cloth },
	{ "_ZN14CObjectStorage6UpdateEm", (void **)&real_part_objects, (void *)hook_part_objects },
	{ "_ZN9CAIMaster11UpdateStateEv", (void **)&real_part_ai, (void *)hook_part_ai },
	{ "_ZN7CCombat6UpdateEv", (void **)&real_part_combat, (void *)hook_part_combat },
	{ "_ZN3Gob6RenderEv", (void **)&real_part_gob_render, (void *)hook_part_gob_render },
	{ "_ZN5Scene20RenderStaticGeometryEv", (void **)&real_part_static, (void *)hook_part_static },
	/* the device's draw calls: through the IDirect3DDevice9 interface, whose
	 * table holds these thunks */
	{ "_ZThn12_N19IDirect3DDevice_Mac20DrawIndexedPrimitiveE17_D3DPRIMITIVETYPEijjjj", (void **)&real_part_dip,
	  (void *)hook_part_dip },
	{ "_ZThn12_N19IDirect3DDevice_Mac13DrawPrimitiveE17_D3DPRIMITIVETYPEjj", (void **)&real_part_dp,
	  (void *)hook_part_dp },
	{ "_ZThn12_N19IDirect3DDevice_Mac22DrawIndexedPrimitiveUPE17_D3DPRIMITIVETYPEjjjPKv10_D3DFORMATS2_j",
	  (void **)&real_part_dipup, (void *)hook_part_dipup },
	{ "_ZThn12_N19IDirect3DDevice_Mac15DrawPrimitiveUPE17_D3DPRIMITIVETYPEjPKvj", (void **)&real_part_dpup,
	  (void *)hook_part_dpup },
	{ "_ZN19IDirect3DDevice_Mac11SyncGLStateEv", (void **)&real_part_sync_state, (void *)hook_part_sync_state },
	{ "_ZN19IDirect3DDevice_Mac14ASLSyncShadersEv", (void **)&real_part_sync_shaders,
	  (void *)hook_part_sync_shaders },
	{ "_ZN19IDirect3DDevice_Mac15MacEnableArraysEjPi", (void **)&real_part_arrays, (void *)hook_part_arrays },
	{ "_ZN8CAppBase6UpdateEi", (void **)&real_app_update, (void *)hook_app_update },
	{ "_ZN11CGuiManager4DrawEf", (void **)&real_gui_draw, (void *)hook_gui_draw },
	{ "_ZN9CExoSound6UpdateEP10CAurCamerai", (void **)&real_sound_update, (void *)hook_sound_update },
	{ "Sleep", (void **)&real_sleep, (void *)hook_sleep },
	{ "_ZN5Scene6RenderEv", (void **)&real_scene_render, (void *)hook_scene_render },
	{ "_ZN5Scene11RenderStageEi", (void **)&real_scene_render_stage, (void *)hook_scene_render_stage },
	{ "_ZN5Scene13RenderShadowsEv", (void **)&real_scene_render_shadows, (void *)hook_scene_render_shadows },
	{ "_ZN15CAurTriangleBin16RenderGrassPolysERK6VectorP5Scene", (void **)&real_render_grass, (void *)hook_render_grass },
};

#define SETTINGS_MAX_LINES 200    /* lines without an override */

static int (*real_get_setting)(const char *section, const char *key, int def, bool opt1, bool opt2);
static int setting_lines;

static int hook_get_setting(const char *section, const char *key, int def, bool opt1, bool opt2) {
	if (section && key && strcmp(section, "Sound") == 0) {
		if (strcmp(key, "VoiceVolume") == 0)
			def = 100;
		else if (strcmp(key, "SoundFXVolume") == 0 || strcmp(key, "MusicVolume") == 0 ||
		         strcmp(key, "MovieVolume") == 0)
			def = 75;
	}
	int game = real_get_setting(section, key, def, opt1, opt2);
	int value = game;
	const char *why = cfg_lookup(section, key, &value) ? "settings.ini" : NULL;

	if (section != NULL && key != NULL && strcmp(section, "Render") == 0 && strcmp(key, "SkinSW") == 0) {
		value = 0;
		why = "skin on the GPU";
	}
	/* FramePacing: the screen paces the frames, the game's sleep would only
	 * throw away the slack a quick frame leaves (pacing.c) */
	if (section != NULL && key != NULL && pacing_on() && strcmp(section, "Game") == 0 &&
	    strcmp(key, "ClampFPS") == 0) {
		value = 0;
		why = "frame pacing (FramePacing=1)";
	}
	/* Overrides are always logged, the other reads up to the limit. */
	if (why == NULL && setting_lines >= SETTINGS_MAX_LINES)
		return value;
	setting_lines++;
	if (section == NULL)
		section = "?";
	if (why != NULL)
		log_printf("[settings] %s/%s = %d (default %d), overridden to %d: %s",
		           section, key != NULL ? key : "?", game, def, value, why);
	else
		log_printf("[settings] %s/%s = %d (default %d)", section, key != NULL ? key : "?", game, def);
	return value;
}

#define SND_QUEUE 64      /* volume changes waiting for the helper */
#define SND_RING 64       /* finished streams waiting to be closed */
#define SND_STARTED 8     /* samples the game thread started lately (a ring) */

enum {
	LISTENER_POSITION = 1 << 0,
	LISTENER_ORIENTATION = 1 << 1,
	LISTENER_VELOCITY = 1 << 2,
	LISTENER_DISTANCE = 1 << 3,
	LISTENER_DOPPLER = 1 << 4,
	LISTENER_ROLLOFF = 1 << 5,
	LISTENER_REVERB = 1 << 6,      /* the master reverb (SoundHelper) */
};

typedef struct {
	void *driver;              /* HDIGDRIVER of the last call */
	float position[3];
	float orientation[6];      /* face x y z, up x y z */
	float velocity[4];         /* x y z per ms, magnitude */
	float distance_factor;
	float doppler_factor;
	float rolloff_factor;
	void *reverb_driver;       /* AIL_set_digital_master_reverb's arguments */
	int reverb_bus;
	float reverb_decay, reverb_predelay, reverb_damping;
	unsigned pending;          /* LISTENER_* values not yet set */
} snd_listener_t;

typedef struct {
	void *sample;              /* HSAMPLE */
	float volume;
	float pan;
} snd_volume_t;

/* Miles' stream handle: the sample that plays the stream is its 4th word. */
typedef struct {
	uint32_t head[3];
	void *sample;
} miles_stream_t;

static plat_mutex_t snd_lock;
static volatile int snd_closed;           /* the driver closes: no more queueing */
static volatile int snd_hold;             /* the helper waits while set (never set in 0.1.20) */
static volatile int snd_busy;             /* the helper is in a pass */
static int snd_helper_running;            /* set once the thread runs (not read in 0.1.20) */
static snd_listener_t snd_listener;
static int snd_num_volumes;
static snd_volume_t snd_volumes[SND_QUEUE];
static void *volatile snd_volume_busy;    /* the sample whose volume the helper sets now */
static int snd_num_closes;
static int snd_close_head;
static miles_stream_t *snd_closes[SND_RING];
static miles_stream_t *volatile snd_close_busy;   /* the stream the helper closes now */
static int snd_in_update_streams;         /* the game thread is in SOUNDAPI_UpdateAllStreams */
static int snd_in_set_param;              /* ... in SOUNDAPI_SetParam */
static unsigned snd_started_count;
static void *snd_started[SND_STARTED];
static uint32_t snd_started_frame[SND_STARTED];

/* Code ranges in libJadeEmpireCore.so: Miles, and Bink (which feeds its
 * audio through Miles); set once the layout is checked. */
static uintptr_t snd_miles_start, snd_miles_end;
static uintptr_t snd_bink_start, snd_bink_end;

/* Counters (gp_counters) */
static uint32_t snd_listener_values;
static uint32_t snd_listener_passes;
static uint32_t snd_volumes_queued;
static uint32_t snd_volumes_replaced;
static uint32_t snd_volumes_at_start;
static uint32_t snd_volumes_early;
static uint32_t snd_volumes_dropped;
static uint32_t snd_streams_closed;
static uint32_t snd_stops_closed;          /* of them closed for SOUNDAPI_Stop and the like */
static uint32_t snd_reverbs_queued;
static uint32_t snd_game_waits;
static uint32_t snd_game_wait_us;
static uint32_t snd_open_retries, snd_retry_success, snd_close_peak;

static void (*real_set_listener_position)(void *dig, float x, float y, float z);
static void (*real_set_listener_orientation)(void *dig, float x_face, float y_face, float z_face,
                                             float x_up, float y_up, float z_up);
static void (*real_set_listener_velocity)(void *dig, float dx_per_ms, float dy_per_ms, float dz_per_ms,
                                          float magnitude);
static void (*real_set_distance_factor)(void *dig, float factor);
static void (*real_set_doppler_factor)(void *dig, float factor);
static void (*real_set_rolloff_factor)(void *dig, float factor);
static void (*real_close_digital_driver)(void *dig);
static void (*real_shutdown)(void);
static void (*real_set_sample_volume_pan)(void *sample, float volume, float pan);
static void (*real_close_stream)(miles_stream_t *stream);
static miles_stream_t *(*real_open_stream)(void *dig, const char *filename, int stream_mem);
static void *(*real_allocate_sample_handle)(void *dig);
static int (*real_set_named_sample_file)(void *sample, const char *suffix, const void *image,
                                         uint32_t size, int block);
static void (*real_start_sample)(void *sample);
static void (*real_stop_sample)(void *sample);
static void (*real_resume_sample)(void *sample);
static void (*real_end_sample)(void *sample);
static void (*real_release_sample_handle)(void *sample);
static void (*real_start_stream)(miles_stream_t *stream);
static void (*real_pause_stream)(miles_stream_t *stream, int onoff);
static void (*real_set_master_reverb)(void *dig, int bus, float decay, float predelay, float damping);
static void (*real_set_error)(const char *message);
static void (*real_update_all_streams)(void);
static void (*real_set_param)(unsigned long id, int param, long value);

static int snd_from_miles(uintptr_t caller) {
	return caller >= snd_miles_start && caller < snd_miles_end;
}

static int snd_from_bink(uintptr_t caller) {
	return caller >= snd_bink_start && caller < snd_bink_end;
}

/* A wait of the game thread for the helper, from t0 (plat_time_us). */
static void snd_waited(uint32_t t0) {
	snd_game_waits++;
	snd_game_wait_us += (uint32_t)plat_time_us() - t0;
}

static void snd_helper_thread(void *arg) {
	(void)arg;
	for (;;) {
		plat_sleep_us(snd_closed ? 100000 : 4000);
		if (snd_hold)
			continue;

		/* The listener values: a copy, set without the lock held. */
		plat_mutex_lock(&snd_lock);
		if (snd_closed) {
			plat_mutex_unlock(&snd_lock);
			continue;
		}
		snd_listener_t l = snd_listener;
		snd_busy = 1;
		snd_listener.pending = 0;
		plat_mutex_unlock(&snd_lock);
		if (l.pending != 0) {
			if (l.pending & LISTENER_POSITION)
				real_set_listener_position(l.driver, l.position[0], l.position[1], l.position[2]);
			if (l.pending & LISTENER_ORIENTATION)
				real_set_listener_orientation(l.driver, l.orientation[0], l.orientation[1], l.orientation[2],
				                              l.orientation[3], l.orientation[4], l.orientation[5]);
			if (l.pending & LISTENER_VELOCITY)
				real_set_listener_velocity(l.driver, l.velocity[0], l.velocity[1], l.velocity[2],
				                           l.velocity[3]);
			if (l.pending & LISTENER_DISTANCE)
				real_set_distance_factor(l.driver, l.distance_factor);
			if (l.pending & LISTENER_DOPPLER)
				real_set_doppler_factor(l.driver, l.doppler_factor);
			if (l.pending & LISTENER_ROLLOFF)
				real_set_rolloff_factor(l.driver, l.rolloff_factor);
			if (l.pending & LISTENER_REVERB)
				real_set_master_reverb(l.reverb_driver, l.reverb_bus, l.reverb_decay, l.reverb_predelay,
				                       l.reverb_damping);
			snd_listener_passes++;
		}

		/* The queued volumes: the first one, then the last moves first. */
		for (;;) {
			plat_mutex_lock(&snd_lock);
			if (snd_closed || snd_num_volumes == 0)
				break;
			snd_volume_t v = snd_volumes[0];
			snd_volumes[0] = snd_volumes[--snd_num_volumes];
			snd_volume_busy = v.sample;
			plat_mutex_unlock(&snd_lock);
			real_set_sample_volume_pan(v.sample, v.volume, v.pan);
			plat_mutex_lock(&snd_lock);
			snd_volume_busy = NULL;
			plat_mutex_unlock(&snd_lock);
		}
		plat_mutex_unlock(&snd_lock);

		/* The finished streams, oldest first. */
		for (;;) {
			plat_mutex_lock(&snd_lock);
			if (snd_closed || snd_num_closes == 0) {
				plat_mutex_unlock(&snd_lock);
				break;
			}
			snd_num_closes--;
			miles_stream_t *stream = snd_closes[snd_close_head];
			snd_close_head = (snd_close_head + 1) % SND_RING;
			snd_close_busy = stream;
			plat_mutex_unlock(&snd_lock);
			if (stream == NULL)
				break;
			real_close_stream(stream);
			plat_mutex_lock(&snd_lock);
			snd_close_busy = NULL;
			plat_mutex_unlock(&snd_lock);
		}

		plat_mutex_lock(&snd_lock);
		snd_busy = 0;
		plat_mutex_unlock(&snd_lock);
	}
}

/* On the game thread: the streams still waiting to be closed are closed
 * now (after the one the helper may be closing). */
static void snd_flush_closes(void) {
	for (;;) {
		plat_mutex_lock(&snd_lock);
		if (snd_close_busy != NULL) {
			uint32_t t0 = (uint32_t)plat_time_us();
			while (snd_close_busy != NULL) {
				plat_mutex_unlock(&snd_lock);
				plat_sleep_us(100);
				plat_mutex_lock(&snd_lock);
			}
			snd_waited(t0);
		}
		if (snd_num_closes == 0)
			break;
		snd_num_closes--;
		miles_stream_t *stream = snd_closes[snd_close_head];
		snd_close_head = (snd_close_head + 1) % SND_RING;
		plat_mutex_unlock(&snd_lock);
		if (stream == NULL)
			return;
		real_close_stream(stream);
	}
	plat_mutex_unlock(&snd_lock);
}

static void snd_stop(void) {
	plat_mutex_lock(&snd_lock);
	snd_listener.pending = 0;
	snd_closed = 1;
	snd_num_volumes = 0;
	if (snd_busy) {
		uint32_t t0 = (uint32_t)plat_time_us();
		while (snd_busy) {
			plat_mutex_unlock(&snd_lock);
			plat_sleep_us(100);
			plat_mutex_lock(&snd_lock);
		}
		snd_waited(t0);
	}
	plat_mutex_unlock(&snd_lock);
	if (real_close_stream != NULL)
		snd_flush_closes();
}

/* With snd_lock held: takes the volume queued for `sample` out of the
 * queue (waiting while the helper sets one for it). 1 when there was one. */
static int snd_take_volume(void *sample, snd_volume_t *out) {
	if (snd_volume_busy == sample) {
		uint32_t t0 = (uint32_t)plat_time_us();
		while (snd_volume_busy == sample) {
			plat_mutex_unlock(&snd_lock);
			plat_sleep_us(100);
			plat_mutex_lock(&snd_lock);
		}
		snd_waited(t0);
	}
	for (int i = 0; i < snd_num_volumes; i++) {
		if (snd_volumes[i].sample == sample) {
			*out = snd_volumes[i];
			snd_volumes[i] = snd_volumes[--snd_num_volumes];
			return 1;
		}
	}
	return 0;
}

/* Before the game does something else with a sample: its queued volume
 * is set first. */
static void snd_set_queued_volume(void *sample) {
	snd_volume_t v;

	plat_mutex_lock(&snd_lock);
	int found = snd_take_volume(sample, &v);
	plat_mutex_unlock(&snd_lock);
	if (found) {
		real_set_sample_volume_pan(v.sample, v.volume, v.pan);
		snd_volumes_early++;
	}
}

/* The sample is released or its stream closed: its queued volume goes. */
static void snd_drop_queued_volume(void *sample) {
	snd_volume_t v;

	plat_mutex_lock(&snd_lock);
	int found = snd_take_volume(sample, &v);
	plat_mutex_unlock(&snd_lock);
	if (found)
		snd_volumes_dropped++;
}

/* Samples the game thread starts: a volume set in the same frame is set
 * at once, so the sound does not start at the old volume. */
static void snd_note_started(void *sample) {
	unsigned i = snd_started_count++ & (SND_STARTED - 1);
	snd_started[i] = sample;
	snd_started_frame[i] = prof_frame_count();
}

static int snd_started_this_frame(void *sample) {
	uint32_t frame = prof_frame_count();
	for (int i = 0; i < SND_STARTED; i++)
		if (snd_started[i] == sample && snd_started_frame[i] == frame)
			return 1;
	return 0;
}

/* Streams the helper is closing or still has to close. */
static int snd_closes_pending(void) {
	plat_mutex_lock(&snd_lock);
	int pending = snd_num_closes != 0 || snd_close_busy != NULL;
	plat_mutex_unlock(&snd_lock);
	return pending;
}

/* ---- the listener (ListenerThread) ---- */

static void hook_set_listener_position(void *dig, float x, float y, float z) {
	if (snd_closed) {
		real_set_listener_position(dig, x, y, z);
		return;
	}
	plat_mutex_lock(&snd_lock);
	if (!snd_closed) {
		snd_listener.pending |= LISTENER_POSITION;
		snd_listener.driver = dig;
		snd_listener.position[0] = x;
		snd_listener.position[1] = y;
		snd_listener.position[2] = z;
	}
	plat_mutex_unlock(&snd_lock);
	snd_listener_values++;
}

static void hook_set_listener_orientation(void *dig, float x_face, float y_face, float z_face,
                                          float x_up, float y_up, float z_up) {
	if (snd_closed) {
		real_set_listener_orientation(dig, x_face, y_face, z_face, x_up, y_up, z_up);
		return;
	}
	plat_mutex_lock(&snd_lock);
	if (!snd_closed) {
		snd_listener.pending |= LISTENER_ORIENTATION;
		snd_listener.driver = dig;
		snd_listener.orientation[0] = x_face;
		snd_listener.orientation[1] = y_face;
		snd_listener.orientation[2] = z_face;
		snd_listener.orientation[3] = x_up;
		snd_listener.orientation[4] = y_up;
		snd_listener.orientation[5] = z_up;
	}
	plat_mutex_unlock(&snd_lock);
	snd_listener_values++;
}

static void hook_set_listener_velocity(void *dig, float dx_per_ms, float dy_per_ms, float dz_per_ms,
                                       float magnitude) {
	if (snd_closed) {
		real_set_listener_velocity(dig, dx_per_ms, dy_per_ms, dz_per_ms, magnitude);
		return;
	}
	plat_mutex_lock(&snd_lock);
	if (!snd_closed) {
		snd_listener.pending |= LISTENER_VELOCITY;
		snd_listener.velocity[0] = dx_per_ms;
		snd_listener.velocity[1] = dy_per_ms;
		snd_listener.velocity[2] = dz_per_ms;
		snd_listener.velocity[3] = magnitude;
		snd_listener.driver = dig;
	}
	plat_mutex_unlock(&snd_lock);
	snd_listener_values++;
}

static void hook_set_distance_factor(void *dig, float factor) {
	if (snd_closed) {
		real_set_distance_factor(dig, factor);
		return;
	}
	plat_mutex_lock(&snd_lock);
	if (!snd_closed) {
		snd_listener.pending |= LISTENER_DISTANCE;
		snd_listener.driver = dig;
		snd_listener.distance_factor = factor;
	}
	plat_mutex_unlock(&snd_lock);
	snd_listener_values++;
}

static void hook_set_doppler_factor(void *dig, float factor) {
	if (snd_closed) {
		real_set_doppler_factor(dig, factor);
		return;
	}
	plat_mutex_lock(&snd_lock);
	if (!snd_closed) {
		snd_listener.pending |= LISTENER_DOPPLER;
		snd_listener.driver = dig;
		snd_listener.doppler_factor = factor;
	}
	plat_mutex_unlock(&snd_lock);
	snd_listener_values++;
}

static void hook_set_rolloff_factor(void *dig, float factor) {
	if (snd_closed) {
		real_set_rolloff_factor(dig, factor);
		return;
	}
	plat_mutex_lock(&snd_lock);
	if (!snd_closed) {
		snd_listener.pending |= LISTENER_ROLLOFF;
		snd_listener.driver = dig;
		snd_listener.rolloff_factor = factor;
	}
	plat_mutex_unlock(&snd_lock);
	snd_listener_values++;
}

static void hook_close_digital_driver(void *dig) {
	uintptr_t caller = GAME_CALLER();

	if (!snd_from_miles(caller) && !snd_from_bink(caller)) {
		snd_stop();
	} else if (!snd_closed) {
		/* Miles holds its own lock here: waiting for the helper could
		 * deadlock, so the queue stays as it is. */
		snd_closed = 1;
		log_printf("[sound] the driver closes from inside Miles: the helper's queue is left as it is");
	}
	real_close_digital_driver(dig);
}

static void hook_shutdown(void) {
	snd_stop();
	real_shutdown();
}

static const gp_hook_t listener_hooks[] = {
	{ "AIL_set_listener_3D_position", (void **)&real_set_listener_position, (void *)hook_set_listener_position },
	{ "AIL_set_listener_3D_orientation", (void **)&real_set_listener_orientation, (void *)hook_set_listener_orientation },
	{ "AIL_set_listener_3D_velocity", (void **)&real_set_listener_velocity, (void *)hook_set_listener_velocity },
	{ "AIL_set_3D_distance_factor", (void **)&real_set_distance_factor, (void *)hook_set_distance_factor },
	{ "AIL_set_3D_doppler_factor", (void **)&real_set_doppler_factor, (void *)hook_set_doppler_factor },
	{ "AIL_set_3D_rolloff_factor", (void **)&real_set_rolloff_factor, (void *)hook_set_rolloff_factor },
	{ "AIL_close_digital_driver", (void **)&real_close_digital_driver, (void *)hook_close_digital_driver },
	{ "AIL_shutdown", (void **)&real_shutdown, (void *)hook_shutdown },
};

/* ---- volumes and streams (SoundHelper) ---- */

static void hook_set_sample_volume_pan(void *sample, float volume, float pan) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller)) {
			/* Volumes the game thread sets from SOUNDAPI_SetParam are queued,
			 * unless their sound started this frame. */
			if (snd_in_set_param && prof_track_locks()) {
				if (snd_started_this_frame(sample)) {
					snd_volumes_at_start++;
				} else {
					plat_mutex_lock(&snd_lock);
					if (!snd_closed) {
						for (int i = 0; i < snd_num_volumes; i++) {
							if (snd_volumes[i].sample == sample) {
								snd_volumes_replaced++;
								snd_volumes[i].pan = pan;
								snd_volumes[i].volume = volume;
								plat_mutex_unlock(&snd_lock);
								snd_volumes_queued++;
								return;
							}
						}
						if (snd_num_volumes < SND_QUEUE) {
							snd_volume_t *v = &snd_volumes[snd_num_volumes++];
							v->sample = sample;
							v->pan = pan;
							v->volume = volume;
							plat_mutex_unlock(&snd_lock);
							snd_volumes_queued++;
							return;
						}
					}
					plat_mutex_unlock(&snd_lock);
				}
			}
			/* Set now: a volume still queued for the sample is older. */
			snd_drop_queued_volume(sample);
		}
	}
	real_set_sample_volume_pan(sample, volume, pan);
}

static void hook_set_master_reverb(void *dig, int bus, float decay, float predelay, float damping) {
	uintptr_t caller = GAME_CALLER();
	if (!snd_closed && !snd_from_miles(caller) && !snd_from_bink(caller) && prof_track_locks()) {
		plat_mutex_lock(&snd_lock);
		if (!snd_closed) {
			snd_listener.pending |= LISTENER_REVERB;
			snd_listener.reverb_driver = dig;
			snd_listener.reverb_bus = bus;
			snd_listener.reverb_decay = decay;
			snd_listener.reverb_predelay = predelay;
			snd_listener.reverb_damping = damping;
			plat_mutex_unlock(&snd_lock);
			snd_reverbs_queued++;
			return;
		}
		plat_mutex_unlock(&snd_lock);
	}
	real_set_master_reverb(dig, bus, decay, predelay, damping);
}

static void hook_close_stream(miles_stream_t *stream) {
	if (stream != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller)) {
			if (stream->sample != NULL)
				snd_drop_queued_volume(stream->sample);

			if (prof_track_locks()) {
				if (!snd_in_update_streams)
					snd_stops_closed++;
				plat_mutex_lock(&snd_lock);
				if (!snd_closed && snd_num_closes < SND_RING) {
					snd_closes[(snd_close_head + snd_num_closes++) % SND_RING] = stream;
					if ((unsigned)snd_num_closes > snd_close_peak)
						snd_close_peak = snd_num_closes;
					plat_mutex_unlock(&snd_lock);
					snd_streams_closed++;
					return;
				}
				plat_mutex_unlock(&snd_lock);
			}
		}
	}
	real_close_stream(stream);
}

/* Opening a stream fails while too many are open: when some wait to be
 * closed, they are closed now and the open is tried again. */
static miles_stream_t *hook_open_stream(void *dig, const char *filename, int stream_mem) {
	/* A sound effect decoded before plays from its PCM image (sndcache.c). */
	char pcm_name[200];
	if (!snd_from_bink(GAME_CALLER()) && sndcache_stream_name(filename, pcm_name, sizeof(pcm_name))) {
		miles_stream_t *pcm = real_open_stream(dig, pcm_name, stream_mem);
		sndcache_opened(pcm != NULL);
		if (pcm != NULL)
			return pcm;
		real_set_error(NULL);
	}
	miles_stream_t *stream = real_open_stream(dig, filename, stream_mem);

	if (stream == NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller) && snd_closes_pending()) {
			snd_flush_closes();
			stream = real_open_stream(dig, filename, stream_mem);
			snd_open_retries++;
			snd_retry_success += stream != NULL;
			if (stream != NULL)
				real_set_error(NULL);
		}
	}
	return stream;
}

/* The same for sample handles (streams hold one each). */
static void *hook_allocate_sample_handle(void *dig) {
	void *sample = real_allocate_sample_handle(dig);
	uintptr_t caller = GAME_CALLER();

	if (sample == NULL && !snd_from_miles(caller) && snd_closes_pending()) {
		snd_flush_closes();
		sample = real_allocate_sample_handle(dig);
		snd_open_retries++;
		snd_retry_success += sample != NULL;
		if (sample != NULL)
			real_set_error(NULL);
	}
	return sample;
}

static int hook_set_named_sample_file(void *sample, const char *suffix, const void *image, uint32_t size,
                                      int block) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller))
			snd_set_queued_volume(sample);
	}
	return real_set_named_sample_file(sample, suffix, image, size, block);
}

static void hook_start_sample(void *sample) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller)) {
			snd_set_queued_volume(sample);
			if (prof_track_locks())
				snd_note_started(sample);
		}
	}
	real_start_sample(sample);
}

static void hook_stop_sample(void *sample) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller))
			snd_set_queued_volume(sample);
	}
	real_stop_sample(sample);
}

static void hook_resume_sample(void *sample) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller)) {
			snd_set_queued_volume(sample);
			if (prof_track_locks())
				snd_note_started(sample);
		}
	}
	real_resume_sample(sample);
}

static void hook_end_sample(void *sample) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller))
			snd_set_queued_volume(sample);
	}
	real_end_sample(sample);
}

static void hook_release_sample_handle(void *sample) {
	if (sample != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller))
			snd_drop_queued_volume(sample);
	}
	real_release_sample_handle(sample);
}

static void hook_start_stream(miles_stream_t *stream) {
	if (stream != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller) && stream->sample != NULL) {
			void *sample = stream->sample;
			snd_set_queued_volume(sample);
			if (prof_track_locks())
				snd_note_started(sample);
		}
	}
	real_start_stream(stream);
}

static void hook_pause_stream(miles_stream_t *stream, int onoff) {
	if (stream != NULL) {
		uintptr_t caller = GAME_CALLER();
		if (!snd_from_miles(caller) && !snd_from_bink(caller) && stream->sample != NULL) {
			void *sample = stream->sample;
			snd_set_queued_volume(sample);
			if (onoff == 0 && prof_track_locks())    /* resumed */
				snd_note_started(sample);
		}
	}
	real_pause_stream(stream, onoff);
}

/* The game's sound code: marks when the game thread is inside it. */
static void hook_update_all_streams(void) {
	if (prof_track_locks()) {
		snd_in_update_streams = 1;
		real_update_all_streams();
		snd_in_update_streams = 0;
		return;
	}
	real_update_all_streams();
}

static void hook_set_param(unsigned long id, int param, long value) {
	if (prof_track_locks()) {
		snd_in_set_param = 1;
		real_set_param(id, param, value);
		snd_in_set_param = 0;
		return;
	}
	real_set_param(id, param, value);
}

/* Functions whose addresses tell that this is the expected build of the
 * game: they border the Miles and Bink code (offsets from the base). */
static const struct {
	const char *name;
	uint32_t offset;
} snd_layout[] = {
	{ "_ZN21FTCharToGlyphIndexMapD0Ev", 0x62bc44 },   /* Miles starts after it, at 0x62bc94 */
	{ "IMG_isBMP", 0x6615a0 },                        /* the first function after Miles */
	{ "BinkOpenRADSS2", 0x67a1d4 },                   /* where Bink starts */
	{ "rrstpcpy", 0x696e38 },                         /* the first function after Bink */
};

static const gp_hook_t sound_hooks[] = {
	{ "AIL_set_sample_volume_pan", (void **)&real_set_sample_volume_pan, (void *)hook_set_sample_volume_pan },
	{ "AIL_close_stream", (void **)&real_close_stream, (void *)hook_close_stream },
	{ "AIL_open_stream", (void **)&real_open_stream, (void *)hook_open_stream },
	{ "AIL_allocate_sample_handle", (void **)&real_allocate_sample_handle, (void *)hook_allocate_sample_handle },
	{ "AIL_set_named_sample_file", (void **)&real_set_named_sample_file, (void *)hook_set_named_sample_file },
	{ "AIL_start_sample", (void **)&real_start_sample, (void *)hook_start_sample },
	{ "AIL_stop_sample", (void **)&real_stop_sample, (void *)hook_stop_sample },
	{ "AIL_resume_sample", (void **)&real_resume_sample, (void *)hook_resume_sample },
	{ "AIL_end_sample", (void **)&real_end_sample, (void *)hook_end_sample },
	{ "AIL_release_sample_handle", (void **)&real_release_sample_handle, (void *)hook_release_sample_handle },
	{ "AIL_start_stream", (void **)&real_start_stream, (void *)hook_start_stream },
	{ "AIL_pause_stream", (void **)&real_pause_stream, (void *)hook_pause_stream },
	{ "AIL_set_digital_master_reverb", (void **)&real_set_master_reverb, (void *)hook_set_master_reverb },
	{ "AIL_set_error", (void **)&real_set_error, NULL },
	{ "_Z17SOUNDAPI_SetParamm15SOUNDAPI_PARAMSl", (void **)&real_set_param, (void *)hook_set_param },
	{ "_Z25SOUNDAPI_UpdateAllStreamsv", (void **)&real_update_all_streams, (void *)hook_update_all_streams },
};

static unsigned render_log_lines;    /* RenderSystem::Log calls */

static void hook_render_log(const char *fmt, ...) {
	unsigned n = render_log_lines++;
	if (n >= 200 && n % 100 != 0)
		return;

	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt != NULL ? fmt : "", ap);
	va_end(ap);
	size_t len = strlen(line);
	while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n'))
		line[--len] = 0;
	log_printf("[d3d] %s%s", line, n == 200 ? " (from here one line in 100)" : "");
}

#define FOURCC_DXT1 0x31545844u    /* 'DXT1' */
#define FOURCC_DXT3 0x33545844u
#define FOURCC_DXT5 0x35545844u

/* The parts of the game's D3D emulation the hook reads (from the code of
 * ASLSendTextureToCard). */
typedef struct {
	void **vtbl;
	uint8_t pad0[0x3c];
	uint32_t target;           /* 0x40: GL_TEXTURE_2D for 2D textures */
	uint32_t name;             /* 0x44: the GL texture */
	uint8_t pad1[0x54];
	uint8_t dirty;             /* 0x9c: cleared when a level is sent */
} d3d_texture_t;

#define TEXTURE_GET_LEVEL_COUNT 15    /* vtable slot of GetLevelCount() */

typedef struct {
	uint8_t pad0[0x10];
	void *device;              /* 0x10: IDirect3DDevice_Mac */
	uint8_t pad1[4];
	uint32_t format;           /* 0x18: D3DFORMAT (a FourCC for DXT) */
	uint8_t pad2[0x14];
	void *data;                /* 0x30: the level's pixels (malloc'ed by the game) */
	uint8_t pad3[0x30];
	uint8_t srgb;              /* 0x64: sent as sRGB */
	uint8_t sent;              /* 0x65: the level is on the card */
	uint8_t pad4[6];
	d3d_texture_t *texture;    /* 0x6c: the texture it is a level of */
	uint8_t pad5[4];
	uint32_t width;            /* 0x74 */
	uint32_t height;           /* 0x78 */
	uint8_t pad6[0x14];
	uint32_t level;            /* 0x90: mip level */
	uint8_t pad7[0x18];
	uint32_t target;           /* 0xac */
	uint8_t pad8[8];
	uint32_t pbo;              /* 0xb8: pixel buffer the pixels come from, 0 for memory */
} d3d_surface_t;

_Static_assert(offsetof(d3d_texture_t, dirty) == 0x9c, "texture layout");
_Static_assert(offsetof(d3d_surface_t, texture) == 0x6c, "surface layout");
_Static_assert(offsetof(d3d_surface_t, pbo) == 0xb8, "surface layout");

static int (*real_send_texture)(d3d_surface_t *surface);
static void (*real_bind_texture)(void *device, uint32_t target, uint32_t texture, bool unbind);
static void (*real_update_texture_bind)(void *device, uint32_t target, uint32_t texture);
static void (*game_free)(void *p);        /* the free the game's own code calls */
static uintptr_t tex_create_return;       /* return address of ASLCreate's call */

static uint32_t tex_surfaces_left;        /* left to the game: not a level this handles */
static uint32_t tex_levels_left;          /* left to the game: no matching storage */
static uint32_t tex_reserved;             /* storage reserved at creation */
static uint32_t tex_levels_sent;
static uint32_t tex_kb_sent;

static unsigned texture_level_count(d3d_texture_t *tex) {
	return ((unsigned (*)(d3d_texture_t *))tex->vtbl[TEXTURE_GET_LEVEL_COUNT])(tex);
}

static unsigned mip_size(unsigned size, unsigned level) {
	size >>= level;
	return size < 1 ? 1 : size;
}

static int hook_send_texture(d3d_surface_t *s) {
	d3d_texture_t *tex = s->texture;
	void *device = s->device;
	uint32_t format = s->format;

	if (tex == NULL || device == NULL ||
	    (format != FOURCC_DXT1 && format != FOURCC_DXT3 && format != FOURCC_DXT5) ||
	    tex->target != GL_TEXTURE_2D || s->target != GL_TEXTURE_2D || s->pbo != 0 || s->srgb)
		return real_send_texture(s);

	void *data = s->data;
	if (data == NULL && s->sent)
		return 0;    /* D3D_OK: on the card already */
	unsigned width = s->width, height = s->height, level = s->level;
	unsigned levels = texture_level_count(tex);
	if (data == NULL || width - 1 >= 4096 || height - 1 >= 4096 ||
	    ((width & (width - 1)) | (height & (height - 1))) != 0 ||
	    level > 12 || levels - 1 > 12 || level >= levels || tex->name - 1 > 0x3ffe) {
		tex_surfaces_left++;
		return real_send_texture(s);
	}

	GLuint name = tex->name;
	uint32_t gxm_format = format == FOURCC_DXT1 ? SCE_GXM_TEXTURE_BASE_FORMAT_UBC1 :
	                      format == FOURCC_DXT3 ? SCE_GXM_TEXTURE_BASE_FORMAT_UBC2 :
	                                              SCE_GXM_TEXTURE_BASE_FORMAT_UBC3;
	int from_create = GAME_CALLER() == tex_create_return;

	if (level == 0) {
		real_bind_texture(device, GL_TEXTURE_2D, name, false);
	} else {
		/* Further levels go into the storage level 0 reserved: it must be
		 * there, in this format and size. */
		uint32_t tex_w = 0, tex_h = 0, tex_format = 0;
		gt_sync_loader("texture upload");     /* vitaGL is used directly here */
		unsigned tex_levels = vglJeTextureInfo(name, &tex_w, &tex_h, &tex_format);
		if (from_create) {
			real_bind_texture(device, GL_TEXTURE_2D, name, false);
			goto done;
		}
		if (level >= tex_levels || tex_format != gxm_format ||
		    mip_size(tex_w, level) != width || mip_size(tex_h, level) != height) {
			tex_levels_left++;
			return real_send_texture(s);
		}
		real_bind_texture(device, GL_TEXTURE_2D, name, false);
	}

	GLsizei size = ((width + 3) / 4) * ((height + 3) / 4) * (format == FOURCC_DXT1 ? 8 : 16);
	GLenum gl_format = format == FOURCC_DXT1 ? GL_COMPRESSED_RGBA_S3TC_DXT1_EXT :
	                   format == FOURCC_DXT3 ? GL_COMPRESSED_RGBA_S3TC_DXT3_EXT :
	                                           GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
	gt_sync_loader("texture upload");
	vgl_je_tex_levels = levels;
	if (from_create) {
		glCompressedTextureImage2D(name, level, gl_format, width, height, 0, size, NULL);
		vgl_je_tex_levels = 0;
		tex_reserved++;
	} else {
		glCompressedTextureImage2D(name, level, gl_format, width, height, 0, size, data);
		vgl_je_tex_levels = 0;
		tex_levels_sent++;
		tex_kb_sent += ((uint32_t)size + 512) >> 10;
	}
done:
	tex->dirty = 0;
	game_free(data);
	s->data = NULL;
	real_update_texture_bind(device, GL_TEXTURE_2D, name);
	s->sent = 1;
	return 0;
}

static const uint32_t obbvfs_buffer_sites[] = {
	0xeade, 0xeae2, 0xeafa,    /* beginRead */
	0xeb42, 0xeb46, 0xeb58,    /* allocBuffers */
	0xec52, 0xec56, 0xec68,    /* RawCompressed(Stream &, unsigned, unsigned, ...) */
	0xecee, 0xecf2, 0xed04,    /* RawCompressed(Stream &, Mode) */
	0xedd4, 0xedd8, 0xedea,    /* RawCompressed(Stream &) */
};

void gamepatch_obbvfs(so_module_t *obbvfs) {
	int patched = 0, mismatched = 0;

	for (unsigned i = 0; i < NUM_OF(obbvfs_buffer_sites); i++) {
		uint8_t *code = (uint8_t *)(obbvfs->base + obbvfs_buffer_sites[i]);
		if (code[0] == 0x4f && code[1] == 0xf4 && code[2] == 0x80 && (code[3] & 0xf0) == 0x10) {
			uint8_t byte = (code[3] & 0x0f) | 0x30;
			patched++;
			plat_text_write(code + 3, &byte, 1);
			plat_flush_caches(code, 4);
		} else {
			mismatched++;
		}
	}
	log_printf("[patch] libObbVfs: compressed file buffers 1 MB -> 64 KB (%d sites patched, %d did not match)",
	           patched, mismatched);
}

void gp_counters(uint32_t out[GP_NUM_COUNTERS]) {
	out[GP_LISTENER_VALUES] = snd_listener_values;
	out[GP_LISTENER_PASSES] = snd_listener_passes;
	out[GP_VOLUMES_QUEUED] = snd_volumes_queued;
	out[GP_VOLUMES_REPLACED] = snd_volumes_replaced;
	out[GP_VOLUMES_AT_START] = snd_volumes_at_start;
	out[GP_VOLUMES_EARLY] = snd_volumes_early;
	out[GP_VOLUMES_DROPPED] = snd_volumes_dropped;
	out[GP_STREAMS_CLOSED] = snd_streams_closed;
	out[GP_GAME_WAITS] = snd_game_waits;
	out[GP_GAME_WAIT_US] = snd_game_wait_us;
	out[GP_RETRY_SUCCESS] = snd_retry_success;
	out[GP_CLOSE_PEAK] = snd_close_peak;
	out[GP_OPEN_RETRIES] = snd_open_retries;
	out[GP_STOPS_CLOSED] = snd_stops_closed;
	out[GP_REVERBS_QUEUED] = snd_reverbs_queued;
}

void gp_sound_counters(uint32_t *levels_sent, uint32_t *kb_sent, uint32_t *reserved,
                       uint32_t *levels_left, uint32_t *surfaces_left) {
	*levels_sent = tex_levels_sent;
	*kb_sent = tex_kb_sent;
	*reserved = tex_reserved;
	*levels_left = tex_levels_left;
	*surfaces_left = tex_surfaces_left;
}

uint32_t gp_skin_calls(void) {
	return render_log_lines;
}

#define SKIN_CHECK_OFFSET 0x527a40

static void patch_skin_check(so_module_t *core) {
	uint8_t *code = (uint8_t *)(core->base + SKIN_CHECK_OFFSET);

	if (code[0] == 0xbc && code[1] == 0x29 && code[2] == 0x9c && code[3] == 0xbf) {
		uint8_t zero = 0;
		plat_text_write(code, &zero, 1);
		plat_flush_caches(code, 4);
		log_printf("[patch] software skinning is no longer forced on by the vertex constant count");
	} else {
		log_printf("[patch] software skinning check: unexpected code %02x %02x %02x %02x, left alone",
		           code[0], code[1], code[2], code[3]);
	}
}

static void patch_phases(so_module_t *core) {
	int slots = 0, entries = 0, missing = 0;

	sleep_core_base = core->base;
	sleep_core_end = core->text_base + core->text_size;
	sleep_skip_loading = cfg_get_int("AreaLoadSleeps", 0) == 0;
	if (sleep_skip_loading)
		log_printf("[patch] area loads: the 10 ms sleep after each activated object is skipped (AreaLoadSleeps=0)");

	for (unsigned i = 0; i < NUM_OF(phase_hooks); i++) {
		const gp_hook_t *h = &phase_hooks[i];
		void *real = so_symbol(core, h->name);
		*h->real = real;
		if (real == NULL) {
			missing++;
			continue;
		}
		slots += so_patch_import(core, h->name, h->hook);
		entries += so_patch_pointers(core, h->name, h->hook);
	}
	log_printf("[patch] profiler phases: %d call slots and %d table entries hooked, %d functions missing",
	           slots, entries, missing);
}

static void patch_grass(so_module_t *core) {
	int distance = cfg_get_int("GrassDistance", 14);
	float *far_sq = so_symbol(core, "_ZN15CAurTriangleBin19m_fFarRadiusSquaredE");
	float *near_sq = so_symbol(core, "_ZN15CAurTriangleBin20m_fNearRadiusSquaredE");

	if (far_sq == NULL || near_sq == NULL) {
		log_printf("[patch] grass distance: variables not found");
		return;
	}
	int d = distance < 60 ? distance : 60;
	if (d < 0)
		d = 0;
	float game_sq = *far_sq;
	float d_sq = (float)(d * d);
	*far_sq = d_sq;
	*near_sq = d_sq * 0.25f;
	log_printf("[patch] grass drawn out to %d m (the game: %.0f m), fading from %.0f m%s",
	           d, game_sq > 0 ? (double)sqrtf(game_sq) : 0.0, d / 2.0, distance > 0 ? "" : ": no grass");

	/* The wind: out to GrassWind meters (the game: where the fade starts),
	 * every GrassWindEvery frames. */
	int wind = cfg_get_int("GrassWind", 7);
	int every = cfg_get_int("GrassWindEvery", 3);
	if (wind > d / 2)
		wind = d / 2;
	if (wind < 0)
		wind = 0;
	if (every < 1)
		every = 1;
	if (every > 4)
		every = 4;
	real_grass_wind = so_symbol(core, "_ZN15CAurTriangleBin18UpdateGrassForWindEP5Scene");
	int slots = 0;
	if (real_grass_wind != NULL) {
		grass_wind_every = every;
		slots = so_patch_import(core, "_ZN15CAurTriangleBin18UpdateGrassForWindEP5Scene", (void *)hook_grass_wind);
	}
	grass_near_sq = near_sq;
	grass_wind_sq = (float)(wind * wind);
	if (wind == 0)
		log_printf("[patch] grass wind: off, the grass stands still (%d call slots)", slots);
	else
		log_printf("[patch] grass wind: out to %d m (the game: %d m), every %d frame%s (%d call slots)",
		           wind, d / 2, every, every > 1 ? "s, bins taking turns" : "", slots);
}

/* Particles: see the particles hooks. */
static void patch_particles(so_module_t *core) {
	int percent = cfg_get_int("Particles", 35);
	if (percent < 0)
		percent = 0;
	if (percent > 100)
		percent = 100;
	particle_scale = (float)percent / 100.0f;

	static const gp_hook_t hooks[] = {
		{ "_ZN15FountainEmitter6UpdateEf", (void **)&real_fountain_update, (void *)hook_fountain_update },
		{ "_ZN16ExplosionEmitter6UpdateEf", (void **)&real_explosion_update, (void *)hook_explosion_update },
		{ "_ZN11PartEmitter14DoPreRenderingEP5Scenef", (void **)&real_emitter_prerender, (void *)hook_emitter_prerender },
		{ "_ZN11PartEmitter10RenderFuncEv", (void **)&real_emitter_render, (void *)hook_emitter_render },
	};
	int slots = 0, entries = 0, missing = 0;
	for (unsigned i = 0; i < NUM_OF(hooks); i++)
		if ((*hooks[i].real = so_symbol(core, hooks[i].name)) == NULL)
			missing++;
	if (missing != 0) {
		/* the update hooks need their real functions: all or nothing */
		log_printf("[patch] particles: %d functions missing, left alone", missing);
		return;
	}
	for (unsigned i = 0; i < NUM_OF(hooks); i++) {
		slots += so_patch_import(core, hooks[i].name, hooks[i].hook);
		entries += so_patch_pointers(core, hooks[i].name, hooks[i].hook);
	}
	log_printf("[patch] particles: %d%% of the game's (%d call slots and %d table entries hooked)",
	           percent, slots, entries);
}

static float lod_scale = 1.0f;
static void (*real_set_cloth_lod)(float far);
static void (*real_set_anim_lod)(float far);
static void (*real_set_dangly_lod)(float far);
static void (*real_set_wind_lod)(float far);

static void lod_log(const char *what, float game) {
	static int lines;
	if (lines < 40) {
		lines++;
		log_printf("[lod] %s out to %.1f (the area: %.1f)", what, (double)(game * lod_scale), (double)game);
	}
}

static void hook_set_cloth_lod(float far) {
	lod_log("cloth simulated", far);
	real_set_cloth_lod(far * lod_scale);
}

static void hook_set_anim_lod(float far) {
	lod_log("whole skeletons animated", far);
	real_set_anim_lod(far * lod_scale);
}

static void hook_set_dangly_lod(float far) {
	lod_log("dangly bones", far);
	real_set_dangly_lod(far * lod_scale);
}

static void hook_set_wind_lod(float far) {
	lod_log("wind on objects", far);
	real_set_wind_lod(far * lod_scale);
}

static void patch_lod(so_module_t *core) {
	int percent = cfg_get_int("LODDistance", 45);
	if (percent < 20)
		percent = 20;
	if (percent > 100)
		percent = 100;
	if (percent == 100)
		return;
	lod_scale = (float)percent / 100.0f;
	static const gp_hook_t hooks[] = {
		{ "_ZN17CAurRenderOptions14SetClothLODFarEf", (void **)&real_set_cloth_lod, (void *)hook_set_cloth_lod },
		{ "_ZN17CAurRenderOptions25SetAnimateHierarchyLODFarEf", (void **)&real_set_anim_lod, (void *)hook_set_anim_lod },
		{ "_ZN17CAurRenderOptions19SetDanglyBoneLODFarEf", (void **)&real_set_dangly_lod, (void *)hook_set_dangly_lod },
		{ "_ZN17CAurRenderOptions19SetWindUpdateLODFarEf", (void **)&real_set_wind_lod, (void *)hook_set_wind_lod },
	};
	int slots = 0;
	for (unsigned i = 0; i < NUM_OF(hooks); i++) {
		*hooks[i].real = so_symbol(core, hooks[i].name);
		if (*hooks[i].real != NULL)
			slots += so_patch_import(core, hooks[i].name, hooks[i].hook);
	}
	log_printf("[patch] level of detail: cloth, animation, dangly bones and wind distances at %d%% of each area's (%d call slots)",
	           percent, slots);
}

static void (*real_update_fog)(void *minimap);
static int fog_every = 1;
static uint32_t fog_last;

static void hook_update_fog(void *minimap) {
	uint32_t frame = prof_frame_count();
	if (fog_every > 1 && frame >= fog_last && frame - fog_last < (uint32_t)fog_every)
		return;
	fog_last = frame;
	real_update_fog(minimap);
}

static void patch_map_fog(so_module_t *core) {
	int every = cfg_get_int("MapFogEvery", 10);
	if (every < 1)
		every = 1;
	if (every > 30)
		every = 30;
	if (every == 1)
		return;
	fog_every = every;
	real_update_fog = so_symbol(core, "_ZN17CPanelAreaMiniMap14UpdateFogOfWarEv");
	if (real_update_fog == NULL)
		return;
	int slots = so_patch_import(core, "_ZN17CPanelAreaMiniMap14UpdateFogOfWarEv", (void *)hook_update_fog);
	int entries = so_patch_pointers(core, "_ZN17CPanelAreaMiniMap14UpdateFogOfWarEv", (void *)hook_update_fog);
	fog_last = 0;
	log_printf("[patch] minimap fog of war: updated every %d frames (%d call slots, %d table entries)",
	           every, slots, entries);
}

#define ROOM_CACHE 512

typedef struct {
	const void *area;
	const void *rooms;
	int num;
	uint32_t x, y, z;
	int room;
} room_ent_t;

static room_ent_t room_cache[ROOM_CACHE];
static int (*real_get_room_index)(void *area, const float *pos);
static uint32_t room_hits, room_misses;

static int hook_get_room_index(void *area, const float *pos) {
	if (area == NULL || pos == NULL || !prof_track_locks())
		return real_get_room_index(area, pos);
	const void *rooms = *(void *const *)((const uint8_t *)area + 0x1c4);
	int num = *(const int *)((const uint8_t *)area + 0x20c);
	uint32_t x, y, z;
	memcpy(&x, &pos[0], 4);
	memcpy(&y, &pos[1], 4);
	memcpy(&z, &pos[2], 4);
	uint32_t h = ((uint32_t)(uintptr_t)area >> 4) ^ (x * 2654435761u) ^ (y * 40503u) ^ (z * 2246822519u);
	h = (h ^ (h >> 15) ^ (h >> 23)) & (ROOM_CACHE - 1);
	room_ent_t *e = &room_cache[h];
	if (e->area == area && e->rooms == rooms && e->num == num && e->x == x && e->y == y && e->z == z) {
		room_hits++;
		return e->room;
	}
	int room = real_get_room_index(area, pos);
	e->area = area;
	e->rooms = rooms;
	e->num = num;
	e->x = x;
	e->y = y;
	e->z = z;
	e->room = room;
	room_misses++;
	return room;
}

static void patch_room_cache(so_module_t *core) {
	if (cfg_get_int("RoomCache", 1) == 0)
		return;
	static const char name[] = "_ZN5CArea12GetRoomIndexERK6Vector";
	real_get_room_index = so_symbol(core, name);
	if (real_get_room_index == NULL)
		return;
	int slots = so_patch_import(core, name, (void *)hook_get_room_index);
	log_printf("[patch] room lookups: the last %d answers of CArea::GetRoomIndex kept (%d call slots)", ROOM_CACHE, slots);
}

static uint64_t speed_last_us;
static uint32_t speed_prev_room_hits, speed_prev_room_misses;

void gp_speed_report(void) {
	uint64_t now = plat_time_us();
	if (speed_last_us == 0) {
		speed_last_us = now;
		return;
	}
	if (now - speed_last_us < 10000000ull)
		return;
	speed_last_us = now;
	char line[1024];
	int n = 0;
	line[0] = '\0';
	uint32_t rh = room_hits - speed_prev_room_hits, rm = room_misses - speed_prev_room_misses;
	speed_prev_room_hits = room_hits;
	speed_prev_room_misses = room_misses;
	if (real_get_room_index != NULL)
		n += snprintf(line + n, sizeof(line) - n, " | room lookups %u, %u of them remembered", rh + rm, rh);
	n += sndcache_report(line + n, (int)sizeof(line) - n);
	n += guicache_report(line + n, (int)sizeof(line) - n);
	n += sleep_report(line + n, (int)sizeof(line) - n);
	n += vbgpu_report(line + n, (int)sizeof(line) - n);
	if (n > 0)
		log_printf("[speed] last 10 s%s", line);
	if (gt_report(line, (int)sizeof(line)) > 0)
		log_printf("[glthread] last 10 s: %s", line);
}

#define REPLY_HEIGHT_OFFSET 0x531a30   /* 48 25: movs r5, #72 */
#define REPLY_PAD_OFFSET    0x532674   /* b2 ee 0e 8a: vmov.f32 s16, #15.0 */
#define REPLY_GAME_HEIGHT   72
#define REPLY_GAME_PAD      15.0f

/* The 8 bit immediate of VMOV.F32 that gives v, or -1 (VFPExpandImm). */
static int vfp_imm8(float v) {
	for (int imm = 0; imm < 256; imm++) {
		uint32_t b = (imm >> 6) & 1;
		uint32_t exp = ((b ^ 1) << 7) | (b ? 0x7c : 0) | ((imm >> 4) & 3);
		uint32_t bits = ((uint32_t)(imm >> 7) << 31) | (exp << 23) | ((uint32_t)(imm & 15) << 19);
		float f;
		memcpy(&f, &bits, sizeof(f));
		if (f == v)
			return imm;
	}
	return -1;
}

static void patch_dialog_replies(so_module_t *core) {
	int height = cfg_get_int("DialogReplyHeight", 28);
	if (height == REPLY_GAME_HEIGHT)
		return;
	if (height < 24)
		height = 24;
	if (height > 96)
		height = 96;

	uint8_t *mov = (uint8_t *)(core->base + REPLY_HEIGHT_OFFSET);
	uint8_t *pad = (uint8_t *)(core->base + REPLY_PAD_OFFSET);
	static const uint8_t mov_game[2] = { 0x48, 0x25 };
	static const uint8_t pad_game[4] = { 0xb2, 0xee, 0x0e, 0x8a };
	if (memcmp(mov, mov_game, sizeof(mov_game)) != 0 || memcmp(pad, pad_game, sizeof(pad_game)) != 0) {
		log_printf("[patch] conversation replies: unexpected code %02x %02x / %02x %02x %02x %02x, left alone",
		           mov[0], mov[1], pad[0], pad[1], pad[2], pad[3]);
		return;
	}

	float padding = REPLY_GAME_PAD - (float)(REPLY_GAME_HEIGHT - height) * 0.5f;
	if (padding < -15.0f)
		padding = -15.0f;
	int imm = vfp_imm8(padding);
	if (imm < 0) {
		padding = (float)(int)(padding + 0.5f);
		imm = vfp_imm8(padding);
	}
	if (imm < 0) {
		log_printf("[patch] conversation replies: padding %.1f cannot be encoded, left alone", (double)padding);
		return;
	}

	uint8_t mov_new[2] = { (uint8_t)height, 0x25 };
	uint8_t pad_new[4] = { (uint8_t)(0xb0 | (imm >> 4)), 0xee, (uint8_t)(0x00 | (imm & 15)), 0x8a };
	plat_text_write(mov, mov_new, sizeof(mov_new));
	plat_text_write(pad, pad_new, sizeof(pad_new));
	plat_flush_caches(mov, sizeof(mov_new));
	plat_flush_caches(pad, sizeof(pad_new));
	log_printf("[patch] conversation replies: bubbles %d high (the game: %d), text padding %.1f (the game: %.0f)",
	           height, REPLY_GAME_HEIGHT, (double)padding, (double)REPLY_GAME_PAD);
}

static void patch_sound(so_module_t *core) {
	if (!cfg_get_int("ListenerThread", 1)) {
		log_printf("[patch] sound: every Miles call on the game thread (settings.ini)");
		return;
	}
	for (unsigned i = 0; i < NUM_OF(listener_hooks); i++) {
		void *real = so_symbol(core, listener_hooks[i].name);
		*listener_hooks[i].real = real;
		if (real == NULL) {
			log_printf("[patch] %s: %s not found, left on the game thread", "sound listener", listener_hooks[i].name);
			return;
		}
	}
	if (plat_mutex_init(&snd_lock, "je_sound") != 0 ||
	    plat_pthread_start("je_sound", snd_helper_thread, NULL, 0x10000, 0) < 0) {
		log_printf("[patch] sound: no helper thread, every Miles call on the game thread");
		return;
	}
	snd_helper_running = 1;
	int slots = 0;
	for (unsigned i = 0; i < NUM_OF(listener_hooks); i++)
		if (listener_hooks[i].hook != NULL)
			slots += so_patch_import(core, listener_hooks[i].name, listener_hooks[i].hook);
	log_printf("[patch] sound listener: made by a helper thread (%d call slots)", slots);

	if (!cfg_get_int("SoundHelper", 1)) {
		log_printf("[patch] sound: volumes and closing streams on the game thread (settings.ini)");
		return;
	}
	/* The caller checks need the code ranges of this build. */
	for (unsigned i = 0; i < NUM_OF(snd_layout); i++) {
		uintptr_t addr = (uintptr_t)so_symbol(core, snd_layout[i].name);
		if ((addr & ~(uintptr_t)1) != core->base + snd_layout[i].offset) {
			log_printf("[patch] sound: not the expected game code (%s), volumes and closing streams stay on the game thread",
			           snd_layout[i].name);
			return;
		}
	}
	snd_miles_start = core->base + 0x62bc94;
	snd_miles_end = core->base + 0x6615a0;
	snd_bink_start = core->base + 0x67a1d4;
	snd_bink_end = core->base + 0x696e38;
	for (unsigned i = 0; i < NUM_OF(sound_hooks); i++) {
		void *real = so_symbol(core, sound_hooks[i].name);
		*sound_hooks[i].real = real;
		if (real == NULL) {
			log_printf("[patch] %s: %s not found, left on the game thread", "sound", sound_hooks[i].name);
			return;
		}
	}
	slots = 0;
	for (unsigned i = 0; i < NUM_OF(sound_hooks); i++)
		if (sound_hooks[i].hook != NULL)
			slots += so_patch_import(core, sound_hooks[i].name, sound_hooks[i].hook);
	log_printf("[patch] sound: volumes, the master reverb and closing streams made by the helper thread (%d call slots)", slots);
}

static void patch_render_log(so_module_t *core) {
	if (so_symbol(core, "_ZN12RenderSystem3LogEPKcz") == NULL) {
		log_printf("[patch] render log: RenderSystem::Log not found");
		return;
	}
	log_printf("[patch] render log: into this log as [d3d] lines instead of logs/d3d.log (%d call slots)",
	           so_patch_import(core, "_ZN12RenderSystem3LogEPKcz", (void *)hook_render_log));
}

#define ASLCREATE_OFFSET 0x5a97d0
#define ASLCREATE_CALL_OFFSET 0x5a9d64

static void patch_textures(so_module_t *core) {
	if (!cfg_get_int("CompressedTextures", 1)) {
		log_printf("[patch] compressed textures: unpacked by the game (settings.ini)");
		return;
	}
	real_send_texture = so_symbol(core, "_ZN20IDirect3DSurface_Mac20ASLSendTextureToCardEv");
	real_bind_texture = so_symbol(core, "_ZN19IDirect3DDevice_Mac14MacBindTextureEjjb");
	real_update_texture_bind = so_symbol(core, "_ZN19IDirect3DDevice_Mac20ASLUpdateTextureBindEjj");
	game_free = so_find_override("free");
	uintptr_t create = (uintptr_t)so_symbol(core,
		"_ZN20IDirect3DSurface_Mac9ASLCreateEP24IDirect3DBaseTexture_Mac16_D3DRESOURCETYPEjjjj20_D3DMULTISAMPLE_TYPEb");
	if (real_send_texture == NULL || real_bind_texture == NULL || real_update_texture_bind == NULL ||
	    create == 0 || game_free == NULL) {
		log_printf("[patch] compressed textures: game functions missing, unpacked by the game");
		return;
	}
	const uint16_t *call = (const uint16_t *)(core->base + ASLCREATE_CALL_OFFSET);
	if ((create & ~(uintptr_t)1) != core->base + ASLCREATE_OFFSET ||
	    (call[0] & 0xf800) != 0xf000 || (call[1] & 0xc000) != 0xc000) {
		log_printf("[patch] compressed textures: not the expected game code, unpacked by the game");
		return;
	}
	tex_create_return = core->base + ASLCREATE_CALL_OFFSET + 4 + 1;    /* after the BLX, Thumb */
	log_printf("[patch] compressed textures: DXT levels go to the GPU as they are (%d call slots)",
	           so_patch_import(core, "_ZN20IDirect3DSurface_Mac20ASLSendTextureToCardEv", (void *)hook_send_texture));
}

static void patch_settings(so_module_t *core) {
	int slots = 0;

	real_get_setting = so_symbol(core, "_ZN18SettingsSerializer10GetSettingEPKcS1_ibb");
	if (real_get_setting != NULL)
		slots = so_patch_import(core, "_ZN18SettingsSerializer10GetSettingEPKcS1_ibb", (void *)hook_get_setting);
	log_printf("[patch] settings reads: %d call slots hooked", slots);
}

static void patch_skin_watch(so_module_t *core) {
	real_lock_pool = so_symbol(core, "_ZN9D3DRender8LockPoolEmmmm");
	real_begin_skinning = so_symbol(core, "_ZN9D3DRender21BeginSoftwareSkinningEv");
	real_end_skinning = so_symbol(core, "_ZN9D3DRender19EndSoftwareSkinningEv");
	skin_bones = so_symbol(core, "g_vbones");
	skin_big_palette = so_symbol(core, "_ZN13VertexProgram22cm_bScreenSpaceShadersE");
	if (real_lock_pool == NULL || real_begin_skinning == NULL || real_end_skinning == NULL)
		return;
	int slots = so_patch_import(core, "_ZN9D3DRender8LockPoolEmmmm", (void *)hook_lock_pool);
	slots += so_patch_import(core, "_ZN9D3DRender21BeginSoftwareSkinningEv", (void *)hook_begin_skinning);
	slots += so_patch_import(core, "_ZN9D3DRender19EndSoftwareSkinningEv", (void *)hook_end_skinning);
	log_printf("[patch] software skinning watch: %d call slots hooked", slots);
}

/* Save panel callbacks run on the UI thread. Only replay a preview with a
 * freshly resolved list selection. Confirmation and write callbacks stay native. */
static void (*save_preview)(void *, void *, int);
static void (*save_panel_exit)(void *, void *, int);
static void (*save_cloud_tick)(void *);
static void *(*save_selected)(void *);
static void *preview_panel, *preview_row;
static int preview_event;
static uint64_t preview_due;
static unsigned preview_delay;

static void queue_save_preview(void *panel, void *row, int event) {
	if (!row) {
		preview_panel = NULL;
		save_preview(panel, row, event);
		return;
	}
	preview_panel = panel;
	preview_row = row;
	preview_event = event;
	preview_due = plat_time_us() + preview_delay;
}

static void update_save_preview(void *panel) {
	save_cloud_tick(panel);
	if (panel != preview_panel || plat_time_us() < preview_due)
		return;
	preview_panel = NULL;
	void *selected = save_selected((char *)panel + 0x394);
	if (selected && selected == preview_row)
		save_preview(panel, selected, preview_event);
}

static void exit_save_preview(void *panel, void *control, int event) {
	preview_panel = NULL;
	save_panel_exit(panel, control, event);
}

static void patch_save_preview(so_module_t *core) {
	const char *focus = "_ZN10CPanelSave13OnEnterButtonEP11CGuiControli";
	const char *tick = "_ZN14CPanelSaveLoad19ShowHideCloudButtonEv";
	const char *exit_panel = "_ZN10CPanelSave6OnExitEP11CGuiControli";
	int delay = cfg_get_int("SavePreviewDelayMs", 150);
	if (delay <= 0)
		return;
	preview_delay = (unsigned)(delay > 1000 ? 1000 : delay) * 1000;
	save_preview = so_symbol(core, focus);
	save_cloud_tick = so_symbol(core, tick);
	save_panel_exit = so_symbol(core, exit_panel);
	save_selected = so_symbol(core, "_ZN11CGuiListBox18GetSelectedControlEv");
	if (((uintptr_t)save_preview & ~(uintptr_t)1) != core->base + 0x46f3fc ||
	    ((uintptr_t)save_selected & ~(uintptr_t)1) != core->base + 0x412020 ||
	    !save_cloud_tick || !save_panel_exit)
		return;
	if (so_patch_import(core, tick, update_save_preview) &&
	    so_patch_import(core, exit_panel, exit_save_preview)) {
		int slots = so_patch_import(core, focus, queue_save_preview);
		log_printf("[menu] save preview delay %u ms, %d focus slots", preview_delay / 1000, slots);
	}
}

void gamepatch_install(so_module_t *core) {
	patch_save_preview(core);
	patch_skin_check(core);
	input_install(core);
	patch_phases(core);
	patch_grass(core);
	patch_particles(core);
	patch_lod(core);
	patch_map_fog(core);
	patch_room_cache(core);
	patch_dialog_replies(core);
	patch_sound(core);
	sndcache_install(core);
	guicache_init();
	patch_render_log(core);
	patch_textures(core);
	patch_settings(core);
	patch_skin_watch(core);
	vbgpu_install(core);
}
