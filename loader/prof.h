#ifndef JE_PROF_H
#define JE_PROF_H

#include <stdint.h>

/* What the game thread is doing, sampled every millisecond by je_prof.
 * The phase is a byte the game thread writes; samplers only read it. */
enum {
	PH_OTHER = 0,     /* game code outside the marked parts */
	PH_LOGIC = 1,     /* game logic */
	PH_RENDER = 2,    /* world render */
	PH_SHADOW = 3,    /* shadows (part of the world render) */
	PH_GUI = 4,
	PH_SOUND = 5,
	PH_GL = 6,        /* inside a GL call (g_glfn says which) */
	PH_SHADER = 7,    /* shader compiles */
	PH_SWAP = 8,      /* buffer swap, mostly waiting for the GPU */
	PH_SLEEP = 9,     /* game-thread Sleep calls */
	PH_FILE = 10,     /* file reads */
	PH_GRASS = 11,    /* grass (part of the world render) */
	PH_PARTICLES = 12, /* particle emitters: updating, moving and drawing particles */
	PH_WIND = 13,     /* grass wind (part of the grass) */
	PH_GLWAIT = 14,   /* waiting for the GL thread (glthread.c) */
	PH_PACE = 15,     /* waiting for the screen (frame pacing, pacing.c) */
	PH_COUNT = 16
};

enum {
	PART_ANIMATE,      /* Scene::Animate: animation of every model */
	PART_CLOTH,        /* PartCloth::AnimateFromBucket: cloth simulation */
	PART_OBJECTS,      /* CObjectStorage::Update: the game objects */
	PART_AI,           /* CAIMaster::UpdateState */
	PART_COMBAT,       /* CCombat::Update */
	PART_GOB_RENDER,   /* Gob::Render: models */
	PART_STATIC,       /* Scene::RenderStaticGeometry: the rooms */
	PART_D3D_DRAW,     /* IDirect3DDevice_Mac draw calls (the D3D layer) */
	PART_SYNC_STATE,   /* IDirect3DDevice_Mac::SyncGLState */
	PART_SYNC_SHADERS, /* IDirect3DDevice_Mac::ASLSyncShaders */
	PART_ARRAYS,       /* IDirect3DDevice_Mac::MacEnableArrays */
	PART_COUNT
};
extern volatile uint32_t g_parts;     /* bit per part the game thread is in */
extern uint8_t g_part_depth[PART_COUNT];
int prof_track_locks(void);
static inline int prof_part_enter(int part) {
	if (!prof_track_locks())
		return 0;
	if (g_part_depth[part]++ == 0)
		g_parts |= 1u << part;
	return 1;
}
static inline void prof_part_leave(int part, int entered) {
	if (entered && --g_part_depth[part] == 0)
		g_parts &= ~(1u << part);
}

extern volatile uint8_t g_phase;     /* PH_* */
extern volatile uint16_t g_glfn;     /* index of the GL function being run (gl_fn_name) */
extern volatile uint8_t g_grass_gl;  /* GL calls made for the grass */
extern volatile uint8_t g_particles_gl; /* GL calls made for particles */

/* The game thread is the one that presents the first frame (prof_frame). */
/* Sets the phase when called on the game thread; returns the old phase,
 * or -1 on other threads (then nothing changed). */
int prof_phase_set(int phase);
/* True on the game thread while lock waits are measured. */
int prof_track_locks(void);
/* A lock wait of `us` microseconds on the game thread; lr is the caller,
 * sp a stack address to search for the game code that asked. */
void prof_lock_wait(void *lr, void *sp, uint32_t us);

void prof_start(void);    /* starts the je_prof sampling thread */
/* Starts the function profiler (pf.h) on the calling thread, which must be
 * the game thread; prof_frame does it itself after frame 300. */
void prof_start_pf(void);
void prof_frame(void);    /* once per presented frame */
uint32_t prof_frame_count(void);

/* [stall] report for a frame that takes too long. */
void stall_report(unsigned frame, unsigned ms, int phase);

#endif
