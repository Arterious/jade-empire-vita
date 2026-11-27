#ifndef JE_GLTHREAD_H
#define JE_GLTHREAD_H

#include <stdint.h>
#include "gl_ids.h"

extern volatile int gt_on;          /* the GL thread runs; the game thread's calls go through it */
extern int gt_cfg;                  /* GLThread is on: element buffer data and program attributes are kept */
extern uintptr_t gt_game_tp;        /* the game thread's thread pointer register */

static inline uintptr_t gt_tp(void) {
#ifdef GT_HOST
	extern uintptr_t gt_host_tp(void);
	return gt_host_tp();
#else
	uintptr_t v;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(v));
	return v;
#endif
}
#define GT_MINE() (gt_tp() == gt_game_tp)

/* ---- the queue (producer side, game thread only) ---- */

/* A command: a header word (op << 22 | words that follow), then its words. */
#define GT_OP_SHIFT 22
#define GT_WORDS_MASK ((1u << GT_OP_SHIFT) - 1)
#define GT_BATCH 24          /* commands put in the queue before the GL thread is told */

typedef struct {
	uint8_t *ring;
	uint32_t mask;           /* ring size - 1 (a power of two) */
	uint32_t wtotal;         /* bytes written so far (wraps) */
	uint32_t room;           /* bytes known free from the write position on */
	uint32_t batch;          /* commands since the GL thread was last told */
	uint32_t count;          /* commands queued (statistics) */
} gt_prod_t;
extern gt_prod_t gt_p;

uint32_t *gt_put_slow(uint32_t op, uint32_t words);
void gt_publish(void);

/* Room for a command of `words` words (after its header); fill them, then gt_commit. */
static inline uint32_t *gt_put(uint32_t op, uint32_t words) {
	uint32_t bytes = (words + 1) << 2;
	if (__builtin_expect(gt_p.room < bytes, 0))
		return gt_put_slow(op, words);
	uint32_t *w = (uint32_t *)(gt_p.ring + (gt_p.wtotal & gt_p.mask));
	w[0] = (op << GT_OP_SHIFT) | words;
	gt_p.wtotal += bytes;
	gt_p.room -= bytes;
	gt_p.count++;
	return w + 1;
}

static inline void gt_commit(void) {
	if (++gt_p.batch >= GT_BATCH)
		gt_publish();
}

static inline uint32_t gt_f2u(float f) {
	union { float f; uint32_t u; } x;
	x.f = f;
	return x.u;
}
static inline float gt_u2f(uint32_t u) {
	union { float f; uint32_t u; } x;
	x.u = u;
	return x.f;
}

/* ---- for the wrappers ---- */

void gt_sync(uint32_t gli);         /* wait until everything queued has run (gli: the function that waits) */
void gt_after(uint32_t gli);        /* a function ran on the game thread: refresh the state copy when needed */
void gt_foreign(uint32_t gli);      /* a GL call from another thread while the GL thread runs */

/* ---- for the rest of the loader ---- */

void gt_init(void);                 /* settings, before any GL call */
void gt_start(void);                /* at the end of the first presented frame (game thread) */
int gt_active(void);                /* gt_on, for modules that do not include this file */
/* je_SDL_GL_SwapWindow with the GL thread on: the swap is queued; waits
 * until the frame before this one has been presented. */
void gt_swap(void);
/* Runs fn(arg) on the GL thread in queue order (or here, at once, when the
 * GL thread is off). */
void gt_call(void (*fn)(void *), void *arg);
/* Waits for the GL thread when it runs (direct GL use by the loader). */
void gt_sync_loader(const char *why);
int gt_render_thread(void);         /* the caller is the GL thread */
/* glBindBuffer(GL_ARRAY_BUFFER, 0) in queue order (vbgpu, before deleting buffer id). */
void gt_unbind_array_buffer(uint32_t id);
/* glDeleteBuffers in queue order (vbgpu). */
void gt_delete_buffer(uint32_t id);

int gt_report(char *out, int size);           /* " | GL thread: ..." for the [speed] line */
void gt_prof_line(void);                      /* [prof] GL thread line, every 10 s */
void gt_crash_note(void);                     /* record GL state on a crash */
void gt_hang_note(unsigned secs);             /* watchdog: no progress for secs seconds */

/* Sampled by the profiler: the GL function the GL thread is running
 * (0xffff: waiting for work). */
extern volatile uint16_t gt_cur_fn;
#define GT_FN_SWAP  0x8001            /* a swap */
#define GT_FN_CALL  0x8002            /* the loader's own work (gt_call) */
#define GT_FN_CHECK 0x8003            /* checks of the state copy's answers */
#define GT_FN_IDLE  0xffff

/* D3DThread (d3dq.c): the D3D layer runs on the GL thread. */
#define GT_FN_D3D 0x8004              /* gt_cur_fn while the GL thread runs the layer's own code */
extern uintptr_t gt_gl_tp;            /* the GL thread's thread pointer register (0 before it runs) */
extern int gt_gl_tid;                 /* its thread id (set before gt_gl_tp) */
extern int gt_gl_big_stack;           /* it has the game thread's stack size (D3DThread) */
extern volatile int gt_d3d;           /* the layer runs on the GL thread: GL calls elsewhere wait first */
/* Room for a queued D3D call: `words` words, then `data_bytes` bytes; NULL
 * when that is too big for one command. gt_commit or gt_publish after. */
uint32_t *gt_d3d_put(uint32_t words, uint32_t data_bytes);
/* A call the game waits for: queued behind everything, then waits until the
 * GL thread has run it (d3dq_run_wait gets `req`). */
void gt_d3d_call_wait(const void *req);
/* The game thread queued a Present: waits only while the GL thread is still
 * on the frame before it. */
void gt_d3d_presented(void);
/* GL thread: the swap of a queued Present is done. */
void gt_d3d_swapped(void);
/* From now on the layer runs on the GL thread (gt_d3d). */
void gt_d3d_begin(void);
/* gt_d3d: a GL call from a thread other than the GL thread waits until the
 * GL thread has run everything handed on. */
void gt_d3d_drain(uint32_t gli);
/* Bytes queued and not run yet. */
uint32_t gt_d3d_queued_bytes(void);

#endif
