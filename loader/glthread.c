/* Single-producer command ring. Counters wrap modulo 2^32. */

#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vitaGL.h>

#include "config.h"
#include "gl_glue.h"
#include "glthread.h"
#include "d3dq.h"
#include "log.h"
#include "plat.h"
#include "prof.h"
#include "usercfg.h"
#include "vitagl_je.h"

#ifndef GT_RING_SIZE
#define GT_RING_SIZE   (8u << 20)        /* (the host test builds a small one too) */
#endif
#define GT_MAX_CMD     (GT_RING_SIZE / 4)
#define GT_MAX_COPY    (1u << 20)        /* bigger texture or buffer uploads run on the game thread */
#define GT_MAX_DRAW    (2u << 20)        /* client data of one draw */
#define GT_SPIN_US     40                /* the game thread spins this long before it sleeps */
#define GT_GL_SPIN_US  300               /* the GL thread: between two draws the game often works longer than 40 us */
#define GT_TRUST_AFTER 64                /* answers compared with vitaGL's before the copy is trusted */
#define GT_CHECK_EVERY 32                /* then one in this many is checked by the GL thread */
#define GT_TRIAL_PATH  DATA_PATH "/glthread_trial"

/* Ops after the GL functions (0 .. GL_NUM_FUNCS - 1). */
enum {
	GT_OP_SWAP = 1000,
	GT_OP_CALL,
	GT_OP_CHECK,
	GT_OP_DELBUF,
	GT_OP_VSC,
	GT_OP_D3D,                          /* D3DThread: a queued call into the D3D layer (d3dq.c) */
	GT_OP_D3D_WAIT,                     /* ... one the game thread waits for */
	GT_OP_WRAP = 1023,
};

/* gt_cur_fn for the GL thread's own work (the profiler names them). */

volatile int gt_on;
int gt_cfg;
uintptr_t gt_game_tp;
gt_prod_t gt_p;
volatile uint16_t gt_cur_fn = GT_FN_IDLE;

uintptr_t gt_gl_tp;                     /* the GL thread's thread pointer */
int gt_gl_tid;                          /* ... and its thread id */
int gt_gl_big_stack;                    /* it has the stack D3DThread needs */
volatile int gt_d3d;                    /* D3DThread: the D3D layer runs on the GL thread (d3dq.c) */
/* Draws run on the game thread again (after gt_sync) once the state copy
 * was wrong about something a draw's copying depends on. */
static volatile int gt_draws_direct;
static int gt_answers = 1;              /* GLThreadAnswers: answer state queries from the copy */
static uint32_t gt_start_frame;

/* Shared between the two threads, each on its own cache lines. */
static struct {
	volatile uint32_t wtotal __attribute__((aligned(64)));   /* the game thread's */
	volatile int gl_sleeping;
	volatile uint32_t rtotal __attribute__((aligned(64)));   /* the GL thread's: bytes run */
	volatile uint32_t frames_done;
	volatile int game_sleeping __attribute__((aligned(64)));
	volatile uint32_t want_rtotal;
	volatile uint32_t want_frames;
	volatile int want_kind;                                   /* 1: rtotal, 2: frames */
} sh;
static plat_signal_t gl_wake, game_wake;
static uint32_t frames_queued;          /* game thread */

/* Statistics (game thread unless noted). */
static struct {
	uint32_t cmds, publishes, gl_wakes, game_sleeps, gl_sleeps;   /* gl_sleeps: GL thread */
	uint32_t wtotal;                                               /* gt_p.wtotal at the last report */
	uint64_t data_bytes;
	uint32_t syncs, sync_us, sync_us_max, refreshes;
	uint32_t pace_waits, pace_us, room_waits;
	uint32_t answers, checks_queued, validations;
	volatile uint32_t checks_done, checks_wrong;                   /* GL thread */
	volatile uint32_t ptr_mismatch;                                /* GL thread */
	uint32_t draws_plain, draws_copied, draws_hinted;
	uint64_t draw_copy_bytes, index_copy_bytes;
	uint32_t range_hits, range_scans;
	uint32_t fb_prog, fb_unknown, fb_noebuf, fb_big, fb_ffp, fb_null, fb_doubt;
	uint32_t foreign;
	uint32_t ebuf_count, ebuf_bytes, ebuf_refused;
	uint32_t vsc_packed;
	uint64_t vsc_saved;
} st, st_prev;
static uint32_t sync_by[GL_NUM_FUNCS + 4];   /* syncs per GL function; + loader reasons */
#define SYNC_LOADER (GL_NUM_FUNCS)
#define SYNC_REFRESH_START (GL_NUM_FUNCS + 1)
#define SYNC_D3D (GL_NUM_FUNCS + 2)                /* D3DThread: a D3D call the game waits for */

/* The real functions (the loader's version or vitaGL's) the copy is read with. */
static void (*r_GetIntegerv)(GLenum, GLint *);
static void (*r_GetFloatv)(GLenum, GLfloat *);
static GLboolean (*r_IsEnabled)(GLenum);
static void (*r_GetVertexAttribiv)(GLuint, GLenum, GLint *);
static void (*r_GetVertexAttribPointerv)(GLuint, GLenum, void **);
static void (*r_ActiveTexture)(GLenum);

/* What the wrappers call: the function behind a wrapper (queued calls run it). */
#define REAL(name) ((__typeof__(&name))(*gl_wraps[GLI_##name].real))

/* ------------------------------------------------------------------ */
/* Waiting                                                             */
/* ------------------------------------------------------------------ */

static inline void gt_relax(void) {
#ifndef GT_HOST
	__asm__ volatile("yield" ::: "memory");
#endif
}

static int gt_want_met(void) {
	/* acquire: the target, written before the kind, is read after it */
	int kind = __atomic_load_n(&sh.want_kind, __ATOMIC_ACQUIRE);
	if (kind == 1)
		return (int32_t)(__atomic_load_n(&sh.rtotal, __ATOMIC_ACQUIRE) - sh.want_rtotal) >= 0;
	if (kind == 2)
		return (int32_t)(__atomic_load_n(&sh.frames_done, __ATOMIC_ACQUIRE) - sh.want_frames) >= 0;
	return 1;
}

/* The game thread waits for the GL thread: kind 1 until rtotal reaches
 * target, kind 2 until frames_done does. */
static void gt_wait(int kind, uint32_t target) {
	sh.want_rtotal = kind == 1 ? target : 0;
	sh.want_frames = kind == 2 ? target : 0;
	__atomic_store_n(&sh.want_kind, kind, __ATOMIC_SEQ_CST);
	uint64_t t0 = 0;
	for (;;) {
		for (uint32_t i = 0; i < 64; i++) {
			if (gt_want_met())
				goto done;
			gt_relax();
		}
		uint64_t now = plat_time_us();
		if (t0 == 0)
			t0 = now;
		if (now - t0 < GT_SPIN_US)
			continue;
		__atomic_store_n(&sh.game_sleeping, 1, __ATOMIC_SEQ_CST);
		if (gt_want_met()) {
			__atomic_store_n(&sh.game_sleeping, 0, __ATOMIC_SEQ_CST);
			goto done;
		}
		st.game_sleeps++;
		plat_signal_wait(&game_wake, 2000);
		__atomic_store_n(&sh.game_sleeping, 0, __ATOMIC_SEQ_CST);
	}
done:
	__atomic_store_n(&sh.want_kind, 0, __ATOMIC_SEQ_CST);
}

/* GL thread: wake the game thread when what it waits for has happened. */
static void gt_wake_game(void) {
	if (__atomic_load_n(&sh.game_sleeping, __ATOMIC_SEQ_CST) && gt_want_met())
		plat_signal_raise(&game_wake);
}

/* ------------------------------------------------------------------ */
/* The queue, game thread side                                         */
/* ------------------------------------------------------------------ */

void gt_publish(void) {
	gt_p.batch = 0;
	st.publishes++;
	__atomic_store_n(&sh.wtotal, gt_p.wtotal, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&sh.gl_sleeping, __ATOMIC_SEQ_CST)) {
		st.gl_wakes++;
		plat_signal_raise(&gl_wake);
	}
}

static void gt_room_update(void) {
	uint32_t used = gt_p.wtotal - __atomic_load_n(&sh.rtotal, __ATOMIC_ACQUIRE);
	uint32_t free_total = GT_RING_SIZE - used;
	uint32_t to_end = GT_RING_SIZE - (gt_p.wtotal & gt_p.mask);
	gt_p.room = free_total < to_end ? free_total : to_end;
}

uint32_t *gt_put_slow(uint32_t op, uint32_t words) {
	uint32_t bytes = (words + 1) << 2;
	for (;;) {
		gt_room_update();
		if (gt_p.room >= bytes)
			break;
		uint32_t to_end = GT_RING_SIZE - (gt_p.wtotal & gt_p.mask);
		if (to_end < bytes && gt_p.room == to_end) {
			/* the rest of the ring is free but too short: the GL thread skips it */
			uint32_t *w = (uint32_t *)(gt_p.ring + (gt_p.wtotal & gt_p.mask));
			w[0] = ((uint32_t)GT_OP_WRAP << GT_OP_SHIFT) | ((to_end >> 2) - 1);
			gt_p.wtotal += to_end;
			continue;
		}
		/* wait until the GL thread has run enough to free the room */
		uint32_t need = bytes + (to_end < bytes ? to_end : 0);
		uint32_t target = gt_p.wtotal - GT_RING_SIZE + need;
		st.room_waits++;
		gt_publish();
		uint8_t phase = g_phase;
		g_phase = PH_GLWAIT;
		gt_wait(1, target);
		g_phase = phase;
	}
	uint32_t *w = (uint32_t *)(gt_p.ring + (gt_p.wtotal & gt_p.mask));
	w[0] = (op << GT_OP_SHIFT) | words;
	gt_p.wtotal += bytes;
	gt_p.room -= bytes;
	gt_p.count++;
	return w + 1;
}

/* A command with `data_bytes` bytes of data after `fixed` words: the data
 * starts at the returned pointer + fixed. NULL when it is too big. */
static uint32_t *gt_put_data(uint32_t op, uint32_t fixed, uint32_t data_bytes) {
	uint32_t words = fixed + ((data_bytes + 3) >> 2);
	if (((words + 1) << 2) > GT_MAX_CMD)
		return NULL;
	st.data_bytes += data_bytes;
	return gt_put(op, words);
}

static void gt_sync_inner(uint32_t reason) {
	if (reason < GL_NUM_FUNCS + 4)
		sync_by[reason]++;
	st.syncs++;
	if (__atomic_load_n(&sh.rtotal, __ATOMIC_ACQUIRE) == gt_p.wtotal)
		return;                             /* everything has run */
	uint64_t t0 = plat_time_us();
	gt_publish();
	uint8_t phase = g_phase;
	g_phase = PH_GLWAIT;
	gt_wait(1, gt_p.wtotal);
	g_phase = phase;
	uint32_t us = (uint32_t)(plat_time_us() - t0);
	st.sync_us += us;
	if (us > st.sync_us_max)
		st.sync_us_max = us;
}

void gt_sync(uint32_t gli) {
	if (!gt_on)
		return;
	if (!GT_MINE()) {
		if (gt_tp() != gt_gl_tp)
			gt_foreign(gli);
		return;
	}
	gt_sync_inner(gli);
}

void gt_sync_loader(const char *why) {
	(void)why;
	if (gt_on && GT_MINE())
		gt_sync_inner(SYNC_LOADER);
}

void gt_foreign(uint32_t gli) {
	static unsigned logged;
	st.foreign++;
	if (logged < 8) {
		logged++;
		log_printf("[glthread] %s called from thread 0x%x, not the game thread, while the GL thread runs",
		           gl_fn_name(gli), plat_thread_id());
	}
}

int gt_active(void) {
	return gt_on;
}

int gt_render_thread(void) {
	return gt_gl_tp != 0 && gt_tp() == gt_gl_tp;
}

/* ------------------------------------------------------------------ */
/* The state copy                                                      */
/* ------------------------------------------------------------------ */

#define GS_ATTRIBS 16
#define GS_UNITS   16
#define GS_TEXTURES_NUM 16384            /* vitaGL TEXTURES_NUM: bigger names are refused */

enum { CAP_BLEND, CAP_DEPTH, CAP_STENCIL, CAP_CULL, CAP_POLYOFF, CAP_COUNT };
static const GLenum cap_enum[CAP_COUNT] = { GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_CULL_FACE,
                                            GL_POLYGON_OFFSET_FILL };

typedef struct {
	uint8_t cfg_known;       /* size, format and stride known */
	uint8_t vbo_known;
	uint8_t size;            /* components */
	uint8_t fmt;             /* SceGxmAttributeFormat */
	uint8_t bpe;
	int8_t cur_size;         /* vitaGL's vertex_attrib_size (glVertexAttrib*): -1 unknown */
	uint32_t stride;         /* as vitaGL keeps it: 0 becomes size * bytes */
	uint32_t ptr;            /* address or buffer offset, as given */
	uint32_t vbo;            /* the array buffer bound when it was given */
} gs_attr_t;

static struct {
	uint32_t active;
	uint32_t tex2d[GS_UNITS];
	uint32_t program;
	uint32_t array_buf, elem_buf;
	uint32_t fb;
	int32_t viewport[4];     /* vitaGL's (glGetIntegerv) */
	int32_t viewport_f[4];   /* the loader's (glGetFloatv) */
	int32_t scissor[4];      /* the loader's */
	uint32_t scissor_test;   /* the loader's */
	uint32_t caps;           /* 1 << CAP_* */
	uint32_t blend[4];       /* source RGB, destination RGB, source alpha, destination alpha */
	uint32_t enabled;        /* attribute arrays */
	gs_attr_t attr[GS_ATTRIBS];
	int32_t max_attribs;
} gs;

/* glPixelStorei, as the game set it (kept from start-up on: upload sizes). */
static int gt_unpack_alignment = 4, gt_unpack_row_length;

static int fmt_of(GLenum type, GLboolean norm, uint8_t *fmt, uint8_t *bpe) {
	switch (type) {
	case GL_HALF_FLOAT:
	case GL_HALF_FLOAT_OES:
		*fmt = SCE_GXM_ATTRIBUTE_FORMAT_F16;
		*bpe = 2;
		return 1;
	case GL_FLOAT:
		*fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32;
		*bpe = 4;
		return 1;
	case GL_SHORT:
		*fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16;
		*bpe = 2;
		return 1;
	case GL_UNSIGNED_SHORT:
		*fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16;
		*bpe = 2;
		return 1;
	case GL_BYTE:
		*fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_S8N : SCE_GXM_ATTRIBUTE_FORMAT_S8;
		*bpe = 1;
		return 1;
	case GL_UNSIGNED_BYTE:
		*fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_U8N : SCE_GXM_ATTRIBUTE_FORMAT_U8;
		*bpe = 1;
		return 1;
	default:
		return 0;
	}
}

/* vitaGL's gxm_vd_fmt_to_gl */
static GLenum fmt_type(uint8_t fmt) {
	switch (fmt) {
	case SCE_GXM_ATTRIBUTE_FORMAT_F16:
		return GL_HALF_FLOAT;
	case SCE_GXM_ATTRIBUTE_FORMAT_S16:
	case SCE_GXM_ATTRIBUTE_FORMAT_S16N:
		return GL_SHORT;
	case SCE_GXM_ATTRIBUTE_FORMAT_U16:
	case SCE_GXM_ATTRIBUTE_FORMAT_U16N:
		return GL_UNSIGNED_SHORT;
	case SCE_GXM_ATTRIBUTE_FORMAT_S8:
	case SCE_GXM_ATTRIBUTE_FORMAT_S8N:
		return GL_BYTE;
	case SCE_GXM_ATTRIBUTE_FORMAT_U8:
	case SCE_GXM_ATTRIBUTE_FORMAT_U8N:
		return GL_UNSIGNED_BYTE;
	default:
		return GL_FLOAT;
	}
}

static int fmt_normalized(uint8_t fmt) {
	return fmt >= SCE_GXM_ATTRIBUTE_FORMAT_U8N && fmt <= SCE_GXM_ATTRIBUTE_FORMAT_S16N;
}

static void gs_refresh(int forget_hidden) {
	GLint v[4];
	GLfloat f[4];
	/* vitaGL's glGetIntegerv where the loader's version (r_GetIntegerv) adds
	 * nothing but a log line (gl_glue.c logs its first 40 calls) */
	v[0] = GL_TEXTURE0;
	glGetIntegerv(GL_ACTIVE_TEXTURE, v);
	uint32_t active = (uint32_t)(v[0] - GL_TEXTURE0);
	if (active >= GS_UNITS)
		active = 0;
	for (uint32_t u = 0; u < GS_UNITS; u++) {
		r_ActiveTexture(GL_TEXTURE0 + u);
		v[0] = 0;
		glGetIntegerv(GL_TEXTURE_BINDING_2D, v);
		gs.tex2d[u] = (uint32_t)v[0];
	}
	r_ActiveTexture(GL_TEXTURE0 + active);
	gs.active = active;
	v[0] = 0;
	glGetIntegerv(GL_CURRENT_PROGRAM, v);
	gs.program = (uint32_t)v[0];
	v[0] = 0;
	glGetIntegerv(GL_ARRAY_BUFFER_BINDING, v);
	gs.array_buf = (uint32_t)v[0];
	v[0] = 0;
	glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, v);
	gs.elem_buf = (uint32_t)v[0];
	v[0] = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, v);
	gs.fb = (uint32_t)v[0];
	memset(v, 0, sizeof(v));
	glGetIntegerv(GL_VIEWPORT, v);
	memcpy(gs.viewport, v, sizeof(v));
	memset(f, 0, sizeof(f));
	r_GetFloatv(GL_VIEWPORT, f);
	for (int i = 0; i < 4; i++)
		gs.viewport_f[i] = (int32_t)f[i];
	memset(v, 0, sizeof(v));
	r_GetIntegerv(GL_SCISSOR_BOX, v);
	memcpy(gs.scissor, v, sizeof(v));
	gs.scissor_test = r_IsEnabled(GL_SCISSOR_TEST) ? 1 : 0;
	gs.caps = 0;
	for (int c = 0; c < CAP_COUNT; c++)
		if (r_IsEnabled(cap_enum[c]))
			gs.caps |= 1u << c;
	static const GLenum blend_names[4] = { GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA, GL_BLEND_DST_ALPHA };
	for (int i = 0; i < 4; i++) {
		v[0] = 0;
		glGetIntegerv(blend_names[i], v);
		gs.blend[i] = (uint32_t)v[0];
	}
	v[0] = 16;
	glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, v);
	gs.max_attribs = v[0];
	gs.enabled = 0;
	for (uint32_t i = 0; i < GS_ATTRIBS; i++) {
		gs_attr_t *a = &gs.attr[i];
		void *p = NULL;
		r_GetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &p);
		a->ptr = (uint32_t)(uintptr_t)p;
		v[0] = 0;
		r_GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, v);
		if (v[0]) {
			GLint size = 0, stride = 0, type = 0, norm = 0, buf = 0;
			gs.enabled |= 1u << i;
			r_GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &size);
			r_GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &stride);
			r_GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &type);
			r_GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &norm);
			r_GetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buf);
			a->vbo = (uint32_t)buf;
			a->vbo_known = 1;
			a->size = (uint8_t)size;
			a->stride = (uint32_t)stride;
			a->cfg_known = fmt_of((GLenum)type, (GLboolean)norm, &a->fmt, &a->bpe);
		} else {
			if (forget_hidden)
				a->cfg_known = a->vbo_known = 0;
		}

		a->cur_size = (int8_t)vgl_je_attrib_cur_size(i);
	}
}

/* ---- what queued calls change (gts_*, game thread) ---- */

void gts_glActiveTexture(GLenum t) {
	if (t - GL_TEXTURE0 < GS_UNITS)
		gs.active = t - GL_TEXTURE0;
}

void gts_glBindTexture(GLenum target, GLuint tex) {
	if (tex < GS_TEXTURES_NUM && target == GL_TEXTURE_2D)
		gs.tex2d[gs.active] = tex;
}

void gts_glBindBuffer(GLenum target, GLuint b) {
	if (target == GL_ARRAY_BUFFER)
		gs.array_buf = b;
	else if (target == GL_ELEMENT_ARRAY_BUFFER)
		gs.elem_buf = b;
}

void gts_glUseProgram(GLuint p) {
	gs.program = p;
}

static void gs_cap(GLenum cap, int on) {
	if (cap == GL_SCISSOR_TEST) {
		gs.scissor_test = on;
		return;
	}
	for (int c = 0; c < CAP_COUNT; c++) {
		if (cap_enum[c] == cap) {
			if (on)
				gs.caps |= 1u << c;
			else
				gs.caps &= ~(1u << c);
			return;
		}
	}
}

void gts_glEnable(GLenum cap) {
	gs_cap(cap, 1);
}

void gts_glDisable(GLenum cap) {
	gs_cap(cap, 0);
}

void gts_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
	gs.viewport_f[0] = x;
	gs.viewport_f[1] = y;
	gs.viewport_f[2] = w;
	gs.viewport_f[3] = h;
	if (w >= 0 && h >= 0) {
		gs.viewport[0] = x;
		gs.viewport[1] = y;
		gs.viewport[2] = w;
		gs.viewport[3] = h;
	}
}

void gts_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
	gs.scissor[0] = x;
	gs.scissor[1] = y;
	gs.scissor[2] = w;
	gs.scissor[3] = h;
}

void gts_glBindFramebuffer(GLenum target, GLuint fb) {
	if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
		gs.fb = fb;
}

static int blend_ok(GLenum f) {
	switch (f) {
	case GL_ZERO:
	case GL_ONE:
	case GL_SRC_COLOR:
	case GL_ONE_MINUS_SRC_COLOR:
	case GL_DST_COLOR:
	case GL_ONE_MINUS_DST_COLOR:
	case GL_SRC_ALPHA:
	case GL_ONE_MINUS_SRC_ALPHA:
	case GL_DST_ALPHA:
	case GL_ONE_MINUS_DST_ALPHA:
	case GL_SRC_ALPHA_SATURATE:
		return 1;
	default:
		return 0;
	}
}

/* vitaGL sets the factors one after the other and stops at a bad one. */
void gts_glBlendFunc(GLenum s, GLenum d) {
	if (!blend_ok(s))
		return;
	gs.blend[0] = gs.blend[2] = s;
	if (!blend_ok(d))
		return;
	gs.blend[1] = gs.blend[3] = d;
}

void gts_glBlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da) {
	if (!blend_ok(s))
		return;
	gs.blend[0] = s;
	if (!blend_ok(d))
		return;
	gs.blend[1] = d;
	if (!blend_ok(sa))
		return;
	gs.blend[2] = sa;
	if (!blend_ok(da))
		return;
	gs.blend[3] = da;
}

void gts_glEnableVertexAttribArray(GLuint i) {
	if (i < GS_ATTRIBS)
		gs.enabled |= 1u << i;
}

void gts_glDisableVertexAttribArray(GLuint i) {
	if (i < GS_ATTRIBS)
		gs.enabled &= ~(1u << i);
}

void gts_glVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
	if (size < 1 || size > 4 || stride < 0 || i >= GS_ATTRIBS)
		return;
	gs_attr_t *a = &gs.attr[i];
	a->ptr = (uint32_t)(uintptr_t)ptr;
	a->vbo = gs.array_buf;
	a->vbo_known = 1;
	uint8_t fmt, bpe;
	if (!fmt_of(type, norm, &fmt, &bpe))
		return;                 /* vitaGL keeps the address and buffer, then refuses the type */
	a->fmt = fmt;
	a->bpe = bpe;
	a->size = (uint8_t)size;
	a->stride = stride ? (uint32_t)stride : (uint32_t)bpe * (uint32_t)size;
	a->cfg_known = 1;
}

static void gs_cur_size(GLuint i, int n) {
	if (i < GS_ATTRIBS)
		gs.attr[i].cur_size = (int8_t)n;
}
void gts_glVertexAttrib1f(GLuint i, GLfloat a) { (void)a; gs_cur_size(i, 1); }
void gts_glVertexAttrib2f(GLuint i, GLfloat a, GLfloat b) { (void)a; (void)b; gs_cur_size(i, 2); }
void gts_glVertexAttrib3f(GLuint i, GLfloat a, GLfloat b, GLfloat c) { (void)a; (void)b; (void)c; gs_cur_size(i, 3); }
void gts_glVertexAttrib4f(GLuint i, GLfloat a, GLfloat b, GLfloat c, GLfloat d) {
	(void)a; (void)b; (void)c; (void)d;
	gs_cur_size(i, 4);
}

/* ---- answers from the copy ---- */

/* One kind of answer: compared with vitaGL's first, then trusted. */
enum {
	QK_TEX2D, QK_ACTIVE, QK_PROGRAM, QK_ARRAY, QK_ELEM, QK_FB, QK_VIEWPORT, QK_SCISSOR, QK_SCISSOR_ON,
	QK_MAXATTR, QK_BLEND,
	QK_IS_SCISSOR, QK_IS_CAP,
	QK_VA_ENABLED, QK_VA_BUFFER, QK_VA_SIZE, QK_VA_STRIDE, QK_VA_TYPE, QK_VA_NORM, QK_VA_POINTER,
	QK_F_VIEWPORT, QK_F_SCISSOR,
	QK_COUNT
};
static const char *const qk_names[QK_COUNT] = {
	"texture binding", "active texture", "program", "array buffer", "element buffer", "framebuffer",
	"viewport", "scissor box", "scissor test", "max attributes", "blend factors",
	"scissor test enabled", "capability enabled",
	"attribute enabled", "attribute buffer", "attribute size", "attribute stride", "attribute type",
	"attribute normalized", "attribute pointer", "viewport (float)", "scissor box (float)",
};
static struct {
	uint32_t agree, answered, sample;
	uint8_t trusted;
	volatile uint8_t distrusted;
} qk[QK_COUNT];

/* The real answer, asked on this thread (the GL thread or, after gt_sync, the game thread). */
static int gs_real(uint32_t gli, uint32_t pname, uint32_t index, int32_t *out) {
	GLint v[4] = { 0, 0, 0, 0 };
	switch (gli) {
	case GLI_glGetIntegerv:
		r_GetIntegerv(pname, v);
		break;
	case GLI_glIsEnabled:
		v[0] = r_IsEnabled(pname) ? 1 : 0;
		break;
	case GLI_glGetVertexAttribiv:
		r_GetVertexAttribiv(index, pname, v);
		break;
	case GLI_glGetVertexAttribPointerv: {
		void *p = NULL;
		r_GetVertexAttribPointerv(index, pname, &p);
		v[0] = (GLint)(uintptr_t)p;
		break;
	}
	case GLI_glGetFloatv: {
		GLfloat f[4] = { 0, 0, 0, 0 };
		r_GetFloatv(pname, f);
		for (int i = 0; i < 4; i++)
			v[i] = (GLint)gt_f2u(f[i]);
		break;
	}
	default:
		return 0;
	}
	memcpy(out, v, sizeof(v));
	return 1;
}

static void gs_mismatch(int kind, uint32_t gli, uint32_t pname, uint32_t index, const int32_t *mine,
                        const int32_t *real, int n, const char *when) {
	log_printf("[glthread] %s: %s(0x%x, index %u) gave %d %d %d %d, the copy had %d %d %d %d (%s): asked of vitaGL from now on",
	           qk_names[kind], gl_fn_name(gli), pname, index, real[0], n > 1 ? real[1] : 0, n > 2 ? real[2] : 0,
	           n > 3 ? real[3] : 0, mine[0], n > 1 ? mine[1] : 0, n > 2 ? mine[2] : 0, n > 3 ? mine[3] : 0, when);
}

static void gs_queue_check(int kind, uint32_t gli, uint32_t pname, uint32_t index, const int32_t *v, int n);

/* A wrong answer about state the draws' copying reads: no more copying. */
static void gs_doubt(int kind) {
	switch (kind) {
	case QK_PROGRAM:
	case QK_ARRAY:
	case QK_ELEM:
	case QK_VA_ENABLED:
	case QK_VA_BUFFER:
	case QK_VA_SIZE:
	case QK_VA_STRIDE:
	case QK_VA_TYPE:
	case QK_VA_NORM:
	case QK_VA_POINTER:
		if (!gt_draws_direct) {
			gt_draws_direct = 1;
			log_printf("[glthread] draws run on the game thread from now on (the state copy was wrong about %s)",
			           qk_names[kind]);
		}
		break;
	default:
		break;
	}
}

/* Finishes a query the copy can answer (v, n values): returns 1 with *out set. */
static int gs_answer(int kind, uint32_t gli, uint32_t pname, uint32_t index, const int32_t *v, int n, int32_t *out) {
	if (qk[kind].distrusted || !gt_answers)
		return 0;
	if (qk[kind].trusted) {
		memcpy(out, v, n * 4);
		qk[kind].answered++;
		st.answers++;
		if ((++qk[kind].sample % GT_CHECK_EVERY) == 0)
			gs_queue_check(kind, gli, pname, index, v, n);
		return 1;
	}
	/* not trusted yet: what vitaGL says, compared */
	gt_sync_inner(gli);
	int32_t real[4];
	if (!gs_real(gli, pname, index, real))
		return 0;
	memcpy(out, real, n * 4);
	st.validations++;
	if (memcmp(real, v, n * 4) != 0) {
		qk[kind].distrusted = 1;
		gs_mismatch(kind, gli, pname, index, v, real, n, "while being compared");
		gs_doubt(kind);
	} else if (++qk[kind].agree == GT_TRUST_AFTER) {
		qk[kind].trusted = 1;
		log_printf("[glthread] %s answers come from the state copy now (%u agreed with vitaGL)", qk_names[kind],
		           GT_TRUST_AFTER);
	}
	return 1;
}

int gtq_glGetIntegerv(GLenum pname, GLint *data) {
	if (!data || !GT_MINE())
		return 0;
	int32_t v[4];
	int n = 1, kind;
	switch (pname) {
	case GL_TEXTURE_BINDING_2D:
		kind = QK_TEX2D;
		v[0] = (int32_t)gs.tex2d[gs.active];
		break;
	case GL_ACTIVE_TEXTURE:
		kind = QK_ACTIVE;
		v[0] = (int32_t)(GL_TEXTURE0 + gs.active);
		break;
	case GL_CURRENT_PROGRAM:
		kind = QK_PROGRAM;
		v[0] = (int32_t)gs.program;
		break;
	case GL_ARRAY_BUFFER_BINDING:
		kind = QK_ARRAY;
		v[0] = (int32_t)gs.array_buf;
		break;
	case GL_ELEMENT_ARRAY_BUFFER_BINDING:
		kind = QK_ELEM;
		v[0] = (int32_t)gs.elem_buf;
		break;
	case GL_FRAMEBUFFER_BINDING:
		kind = QK_FB;
		v[0] = (int32_t)gs.fb;
		break;
	case GL_VIEWPORT:
		kind = QK_VIEWPORT;
		memcpy(v, gs.viewport, 16);
		n = 4;
		break;
	case GL_SCISSOR_BOX:
		kind = QK_SCISSOR;
		memcpy(v, gs.scissor, 16);
		n = 4;
		break;
	case GL_SCISSOR_TEST:
		kind = QK_SCISSOR_ON;
		v[0] = (int32_t)gs.scissor_test;
		break;
	case GL_MAX_VERTEX_ATTRIBS:
		kind = QK_MAXATTR;
		v[0] = gs.max_attribs;
		break;
	case GL_BLEND_SRC_RGB:
	case GL_BLEND_SRC:
		kind = QK_BLEND;
		v[0] = (int32_t)gs.blend[0];
		break;
	case GL_BLEND_DST_RGB:
	case GL_BLEND_DST:
		kind = QK_BLEND;
		v[0] = (int32_t)gs.blend[1];
		break;
	case GL_BLEND_SRC_ALPHA:
		kind = QK_BLEND;
		v[0] = (int32_t)gs.blend[2];
		break;
	case GL_BLEND_DST_ALPHA:
		kind = QK_BLEND;
		v[0] = (int32_t)gs.blend[3];
		break;
	default:
		return 0;
	}
	int32_t out[4];
	if (!gs_answer(kind, GLI_glGetIntegerv, pname, 0, v, n, out))
		return 0;
	memcpy(data, out, n * 4);
	return 1;
}

int gtq_glIsEnabled(GLenum cap, GLboolean *r) {
	if (!GT_MINE())
		return 0;
	int32_t v[1];
	int kind;
	if (cap == GL_SCISSOR_TEST) {
		kind = QK_IS_SCISSOR;
		v[0] = (int32_t)gs.scissor_test;
	} else {
		int c = 0;
		while (c < CAP_COUNT && cap_enum[c] != cap)
			c++;
		if (c == CAP_COUNT)
			return 0;
		kind = QK_IS_CAP;
		v[0] = (gs.caps >> c) & 1;
	}
	int32_t out[4];
	if (!gs_answer(kind, GLI_glIsEnabled, cap, 0, v, 1, out))
		return 0;
	*r = (GLboolean)out[0];
	return 1;
}

int gtq_glGetVertexAttribiv(GLuint index, GLenum pname, GLint *params) {
	if (!params || index >= GS_ATTRIBS || !GT_MINE())
		return 0;
	const gs_attr_t *a = &gs.attr[index];
	int en = (gs.enabled >> index) & 1;
	int32_t v[1];
	int kind;
	switch (pname) {
	case GL_VERTEX_ATTRIB_ARRAY_ENABLED:
		kind = QK_VA_ENABLED;
		v[0] = en;
		break;
	case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING:
		if (en && !a->vbo_known)
			return 0;
		kind = QK_VA_BUFFER;
		v[0] = en ? (int32_t)a->vbo : 0;
		break;
	case GL_VERTEX_ATTRIB_ARRAY_SIZE:
		kind = QK_VA_SIZE;
		if (en) {
			if (!a->cfg_known)
				return 0;
			v[0] = a->size;
		} else {
			if (a->cur_size < 0)
				return 0;
			v[0] = a->cur_size;
		}
		break;
	case GL_VERTEX_ATTRIB_ARRAY_STRIDE:
		if (en && !a->cfg_known)
			return 0;
		kind = QK_VA_STRIDE;
		v[0] = en ? (int32_t)a->stride : 0;
		break;
	case GL_VERTEX_ATTRIB_ARRAY_TYPE:
		if (en && !a->cfg_known)
			return 0;
		kind = QK_VA_TYPE;
		v[0] = en ? (int32_t)fmt_type(a->fmt) : GL_FLOAT;
		break;
	case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED:
		if (en && !a->cfg_known)
			return 0;
		kind = QK_VA_NORM;
		v[0] = en ? fmt_normalized(a->fmt) : 0;
		break;
	default:
		return 0;
	}
	int32_t out[4];
	if (!gs_answer(kind, GLI_glGetVertexAttribiv, pname, index, v, 1, out))
		return 0;
	params[0] = out[0];
	return 1;
}

int gtq_glGetVertexAttribPointerv(GLuint index, GLenum pname, void **pointer) {
	if (!pointer || index >= GS_ATTRIBS || pname != GL_VERTEX_ATTRIB_ARRAY_POINTER || !GT_MINE())
		return 0;
	int32_t v[1] = { (int32_t)gs.attr[index].ptr }, out[4];
	if (!gs_answer(QK_VA_POINTER, GLI_glGetVertexAttribPointerv, pname, index, v, 1, out))
		return 0;
	pointer[0] = (void *)(uintptr_t)(uint32_t)out[0];
	return 1;
}

int gtq_glGetFloatv(GLenum pname, GLfloat *data) {
	if (!data || !GT_MINE())
		return 0;
	const int32_t *src;
	int kind;
	if (pname == GL_VIEWPORT) {
		src = gs.viewport_f;
		kind = QK_F_VIEWPORT;
	} else if (pname == GL_SCISSOR_BOX) {
		src = gs.scissor;
		kind = QK_F_SCISSOR;
	} else {
		return 0;
	}
	int32_t v[4], out[4];
	for (int i = 0; i < 4; i++)
		v[i] = (int32_t)gt_f2u((GLfloat)src[i]);
	if (!gs_answer(kind, GLI_glGetFloatv, pname, 0, v, 4, out))
		return 0;
	for (int i = 0; i < 4; i++)
		data[i] = gt_u2f((uint32_t)out[i]);
	return 1;
}

/* A trusted answer, checked by the GL thread at its place in the queue. */
static void gs_queue_check(int kind, uint32_t gli, uint32_t pname, uint32_t index, const int32_t *v, int n) {
	uint32_t *q = gt_put_data(GT_OP_CHECK, 5 + 4, 0);
	if (!q)
		return;
	q[0] = (uint32_t)kind;
	q[1] = gli;
	q[2] = pname;
	q[3] = index;
	q[4] = (uint32_t)n;
	memset(q + 5, 0, 16);
	memcpy(q + 5, v, n * 4);
	gt_commit();
	st.checks_queued++;
}

/* GL thread */
static void gs_run_check(const uint32_t *q) {
	int kind = (int)q[0];
	int n = (int)q[4];
	int32_t real[4];
	if (kind >= QK_COUNT || n < 1 || n > 4 || !gs_real(q[1], q[2], q[3], real))
		return;
	st.checks_done++;
	if (memcmp(real, q + 5, n * 4) != 0) {
		st.checks_wrong++;
		if (!qk[kind].distrusted) {
			qk[kind].distrusted = 1;
			gs_mismatch(kind, q[1], q[2], q[3], (const int32_t *)(q + 5), real, n, "found by the GL thread");
			gs_doubt(kind);
		}
	}
}

/* ------------------------------------------------------------------ */
/* Kept from start-up on: element buffer data, program attributes       */
/* ------------------------------------------------------------------ */

#define EB_SLOTS   4096
#define EB_MAX_BYTES (48u << 20)
typedef struct {
	uint32_t id;               /* 0: free; ~0u: deleted (the probe goes on) */
	uint32_t size, gen;
	uint8_t *data;             /* NULL: not kept (too big, or written past its size) */
} ebuf_t;
static ebuf_t ebufs[EB_SLOTS];
static uint32_t eb_gen;          /* versions are unique over all buffers (the range cache keys on them) */
static uint32_t eb_dead;         /* deleted slots in the table */

static inline uint32_t eb_hash(uint32_t id) {
	return ((id >> 3) * 2654435761u) >> 20;     /* 12 bits */
}

static ebuf_t *eb_find(uint32_t id) {
	if (!id)
		return NULL;
	uint32_t h = eb_hash(id) & (EB_SLOTS - 1);
	for (uint32_t n = 0; n < EB_SLOTS; n++) {
		ebuf_t *e = &ebufs[(h + n) & (EB_SLOTS - 1)];
		if (e->id == id)
			return e;
		if (e->id == 0)
			return NULL;
	}
	return NULL;
}

static ebuf_t *eb_add(uint32_t id) {
	uint32_t h = eb_hash(id) & (EB_SLOTS - 1);
	for (uint32_t n = 0; n < EB_SLOTS; n++) {
		ebuf_t *e = &ebufs[(h + n) & (EB_SLOTS - 1)];
		if (e->id == 0 || e->id == ~0u) {
			if (e->id == ~0u)
				eb_dead--;
			e->id = id;
			e->size = 0;
			e->gen = ++eb_gen;
			e->data = NULL;
			st.ebuf_count++;
			return e;
		}
	}
	return NULL;
}

static void eb_drop_data(ebuf_t *e) {
	if (e->data) {
		st.ebuf_bytes -= e->size;
		free(e->data);
		e->data = NULL;
	}
	e->size = 0;
	e->gen = ++eb_gen;
}

/* Too many deleted slots make lookups long: the table is built again. */
static void eb_rebuild(void) {
	static ebuf_t old[EB_SLOTS];
	memcpy(old, ebufs, sizeof(ebufs));
	memset(ebufs, 0, sizeof(ebufs));
	eb_dead = 0;
	for (uint32_t i = 0; i < EB_SLOTS; i++) {
		if (old[i].id == 0 || old[i].id == ~0u)
			continue;
		uint32_t h = eb_hash(old[i].id) & (EB_SLOTS - 1);
		while (ebufs[h].id != 0)
			h = (h + 1) & (EB_SLOTS - 1);
		ebufs[h] = old[i];
	}
}

/* The buffer bound to an array or element target. */
static uint32_t gt_bound_buffer(GLenum target) {
	if (gt_on)
		return target == GL_ELEMENT_ARRAY_BUFFER ? gs.elem_buf : target == GL_ARRAY_BUFFER ? gs.array_buf : 0;
	if (target != GL_ELEMENT_ARRAY_BUFFER && target != GL_ARRAY_BUFFER)
		return 0;
	GLint b = 0;          /* the GL thread is not running: vitaGL can be asked here */
	glGetIntegerv(target == GL_ELEMENT_ARRAY_BUFFER ? GL_ELEMENT_ARRAY_BUFFER_BINDING : GL_ARRAY_BUFFER_BINDING, &b);
	return (uint32_t)b;
}

void gt_note_glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum usage) {
	(void)usage;
	if (!GT_MINE() && gt_on)
		return;
	uint32_t id = gt_bound_buffer(target);
	if (!id || size < 0)
		return;
	ebuf_t *e = eb_find(id);
	if (!e) {
		if (target != GL_ELEMENT_ARRAY_BUFFER)
			return;           /* vertex data: not kept */
		e = eb_add(id);
		if (!e)
			return;
	}
	eb_drop_data(e);
	if (st.ebuf_bytes + (uint32_t)size > EB_MAX_BYTES) {
		st.ebuf_refused++;
		return;
	}
	e->data = malloc(size ? (uint32_t)size : 1);
	if (!e->data) {
		st.ebuf_refused++;
		return;
	}
	e->size = (uint32_t)size;
	st.ebuf_bytes += e->size;
	if (data)
		memcpy(e->data, data, (uint32_t)size);
	else
		memset(e->data, 0, (uint32_t)size);
}

void gt_note_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
	if (!GT_MINE() && gt_on)
		return;
	ebuf_t *e = eb_find(gt_bound_buffer(target));
	if (!e || !e->data)
		return;
	if (offset < 0 || size < 0 || (uint32_t)offset + (uint32_t)size > e->size || !data) {
		eb_drop_data(e);        /* what vitaGL makes of it is not followed */
		return;
	}
	memcpy(e->data + offset, data, (uint32_t)size);
	e->gen = ++eb_gen;
}

void gt_note_glDeleteBuffers(GLsizei n, const GLuint *ids) {
	if ((!GT_MINE() && gt_on) || !ids)
		return;
	for (GLsizei i = 0; i < n; i++) {
		ebuf_t *e = eb_find(ids[i]);
		if (e) {
			eb_drop_data(e);
			e->id = ~0u;
			st.ebuf_count--;
			eb_dead++;
		}
	}
	if (eb_dead > EB_SLOTS / 4)
		eb_rebuild();
}

void gt_note_glPixelStorei(GLenum pname, GLint param) {
	if (pname == GL_UNPACK_ALIGNMENT && (param == 1 || param == 2 || param == 4 || param == 8))
		gt_unpack_alignment = param;
	else if (pname == GL_UNPACK_ROW_LENGTH && param >= 0)
		gt_unpack_row_length = param;
}

#define PM_MAX 1024                    /* vitaGL MAX_CUSTOM_PROGRAMS */
static uint32_t pm_mask[PM_MAX + 1];
static uint8_t pm_known[PM_MAX + 1];

void gt_note_glLinkProgram(GLuint prog) {
	if (prog == 0 || prog > PM_MAX)
		return;
	pm_mask[prog] = vgl_je_program_attr_mask(prog);
	pm_known[prog] = 1;
}

void gt_note_glDeleteProgram(GLuint prog) {
	if (prog != 0 && prog <= PM_MAX)
		pm_known[prog] = 0;
}

/* ------------------------------------------------------------------ */
/* Queued calls with data                                              */
/* ------------------------------------------------------------------ */

static int gt_q_uniform(uint32_t gli, GLint loc, GLsizei count, const void *v, uint32_t per, int with_transpose,
                        GLboolean transpose) {
	if (!GT_MINE())
		return 0;
	uint32_t n = (count > 0 && v) ? (uint32_t)count * per : 0;
	if (n > 16384)
		return 0;
	uint32_t fixed = with_transpose ? 4 : 3;
	uint32_t *q = gt_put_data(gli, fixed, n * 4);
	if (!q)
		return 0;
	q[0] = (uint32_t)loc;
	q[1] = (uint32_t)count;
	if (with_transpose)
		q[2] = transpose;
	q[fixed - 1] = v != NULL;
	if (n)
		memcpy(q + fixed, v, n * 4);
	gt_commit();
	return 1;
}

int gtq_glUniform1fv(GLint l, GLsizei c, const GLfloat *v) { return gt_q_uniform(GLI_glUniform1fv, l, c, v, 1, 0, 0); }
int gtq_glUniform2fv(GLint l, GLsizei c, const GLfloat *v) { return gt_q_uniform(GLI_glUniform2fv, l, c, v, 2, 0, 0); }
int gtq_glUniform3fv(GLint l, GLsizei c, const GLfloat *v) { return gt_q_uniform(GLI_glUniform3fv, l, c, v, 3, 0, 0); }
/* The game uploads all 200 vertex constants (3.2 KB) where the shader reads
 * about 22: for a compacted vs_c only those are queued. */
int gtq_glUniform4fv(GLint l, GLsizei c, const GLfloat *v) {
	const uint8_t *reg;
	int n;
	if (v && c > 0 && GT_MINE() && (n = gl_vsc_regs(l, &reg)) > 0) {
		uint32_t *q = gt_put_data(GT_OP_VSC, 3, (uint32_t)n * 16);
		if (q) {
			q[0] = (uint32_t)l;
			q[1] = (uint32_t)c;
			q[2] = (uint32_t)n;
			GLfloat *dst = (GLfloat *)(q + 3);
			for (int i = 0; i < n; i++) {
				if (reg[i] < (uint32_t)c)
					memcpy(dst + i * 4, v + reg[i] * 4, 16);
				else
					memset(dst + i * 4, 0, 16);
			}
			gt_commit();
			st.vsc_packed++;
			if (c > n)
				st.vsc_saved += (uint32_t)(c - n) * 16;
			return 1;
		}
	}
	return gt_q_uniform(GLI_glUniform4fv, l, c, v, 4, 0, 0);
}
int gtq_glUniform1iv(GLint l, GLsizei c, const GLint *v) { return gt_q_uniform(GLI_glUniform1iv, l, c, v, 1, 0, 0); }
int gtq_glUniform2iv(GLint l, GLsizei c, const GLint *v) { return gt_q_uniform(GLI_glUniform2iv, l, c, v, 2, 0, 0); }
int gtq_glUniform3iv(GLint l, GLsizei c, const GLint *v) { return gt_q_uniform(GLI_glUniform3iv, l, c, v, 3, 0, 0); }
int gtq_glUniform4iv(GLint l, GLsizei c, const GLint *v) { return gt_q_uniform(GLI_glUniform4iv, l, c, v, 4, 0, 0); }
int gtq_glUniformMatrix2fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) {
	return gt_q_uniform(GLI_glUniformMatrix2fv, l, c, v, 4, 1, t);
}
int gtq_glUniformMatrix3fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) {
	return gt_q_uniform(GLI_glUniformMatrix3fv, l, c, v, 9, 1, t);
}
int gtq_glUniformMatrix4fv(GLint l, GLsizei c, GLboolean t, const GLfloat *v) {
	return gt_q_uniform(GLI_glUniformMatrix4fv, l, c, v, 16, 1, t);
}

static int gt_q_attrib(uint32_t gli, GLuint index, const GLfloat *v, int n) {
	if (!GT_MINE() || !v)
		return 0;
	uint32_t *q = gt_put_data(gli, 1, n * 4);
	if (!q)
		return 0;
	q[0] = index;
	memcpy(q + 1, v, n * 4);
	gt_commit();
	gs_cur_size(index, n);
	return 1;
}
int gtq_glVertexAttrib1fv(GLuint i, const GLfloat *v) { return gt_q_attrib(GLI_glVertexAttrib1fv, i, v, 1); }
int gtq_glVertexAttrib2fv(GLuint i, const GLfloat *v) { return gt_q_attrib(GLI_glVertexAttrib2fv, i, v, 2); }
int gtq_glVertexAttrib3fv(GLuint i, const GLfloat *v) { return gt_q_attrib(GLI_glVertexAttrib3fv, i, v, 3); }
int gtq_glVertexAttrib4fv(GLuint i, const GLfloat *v) { return gt_q_attrib(GLI_glVertexAttrib4fv, i, v, 4); }

int gtq_glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum usage) {
	if (!GT_MINE() || size < 0)
		return 0;
	uint32_t bytes = data ? (uint32_t)size : 0;
	if (bytes > GT_MAX_COPY)
		return 0;
	uint32_t *q = gt_put_data(GLI_glBufferData, 4, bytes);
	if (!q)
		return 0;
	q[0] = target;
	q[1] = (uint32_t)size;
	q[2] = usage;
	q[3] = data != NULL;
	if (bytes)
		memcpy(q + 4, data, bytes);
	gt_commit();
	return 1;
}

int gtq_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
	if (!GT_MINE() || !data || size < 0 || (uint32_t)size > GT_MAX_COPY)
		return 0;
	uint32_t *q = gt_put_data(GLI_glBufferSubData, 3, (uint32_t)size);
	if (!q)
		return 0;
	q[0] = target;
	q[1] = (uint32_t)offset;
	q[2] = (uint32_t)size;
	memcpy(q + 3, data, (uint32_t)size);
	gt_commit();
	return 1;
}

/* Bytes the game's pixels take with its unpack settings; 0 when unknown. */
static uint32_t gt_pixel_bytes(GLsizei w, GLsizei h, GLenum format, GLenum type) {
	if (w <= 0 || h <= 0)
		return 0;
	int bpp = gl_pixel_size(format, type);
	if (bpp <= 0)
		return 0;
	uint64_t row_px = gt_unpack_row_length > 0 ? (uint64_t)gt_unpack_row_length : (uint64_t)w;
	uint64_t row = row_px * (uint64_t)bpp;
	uint64_t al = (uint64_t)gt_unpack_alignment;
	row = (row + al - 1) / al * al;
	uint64_t total = row * (uint64_t)(h - 1) + (uint64_t)w * (uint64_t)bpp;
	return total > GT_MAX_COPY ? 0 : (uint32_t)total;
}

static int gt_q_teximage(uint32_t gli, const uint32_t *args, GLsizei w, GLsizei h, GLenum format, GLenum type,
                         const GLvoid *pixels) {
	if (!GT_MINE())
		return 0;
	uint32_t bytes = 0;
	if (pixels) {
		bytes = gt_pixel_bytes(w, h, format, type);
		if (!bytes)
			return 0;
	}
	uint32_t *q = gt_put_data(gli, 9, bytes);
	if (!q)
		return 0;
	memcpy(q, args, 8 * 4);
	q[8] = pixels != NULL;
	if (bytes)
		memcpy(q + 9, pixels, bytes);
	gt_commit();
	return 1;
}

int gtq_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format,
                     GLenum type, const GLvoid *pixels) {
	uint32_t a[8] = { target, (uint32_t)level, (uint32_t)internal, (uint32_t)w, (uint32_t)h, (uint32_t)border,
	                  format, type };
	return gt_q_teximage(GLI_glTexImage2D, a, w, h, format, type, pixels);
}

int gtq_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                        GLenum type, const GLvoid *pixels) {
	if (!pixels)
		return 0;
	uint32_t a[8] = { target, (uint32_t)level, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, format, type };
	return gt_q_teximage(GLI_glTexSubImage2D, a, w, h, format, type, pixels);
}

int gtq_glDeleteTextures(GLsizei n, const GLuint *ids) {
	if (!GT_MINE() || n <= 0 || n > 256 || !ids)
		return 0;
	uint32_t *q = gt_put_data(GLI_glDeleteTextures, 1, (uint32_t)n * 4);
	if (!q)
		return 0;
	q[0] = (uint32_t)n;
	memcpy(q + 1, ids, (uint32_t)n * 4);
	gt_commit();
	/* vitaGL unbinds a deleted texture from every unit */
	for (GLsizei i = 0; i < n; i++) {
		uint32_t id = ids[i];
		if (id == 0 || id >= GS_TEXTURES_NUM)
			continue;
		for (int u = 0; u < GS_UNITS; u++)
			if (gs.tex2d[u] == id)
				gs.tex2d[u] = 0;
	}
	return 1;
}

/* ---- draws ---- */

/* Index range of n indices: lowest and highest. */
static void gt_scan(const void *idx, uint32_t n, uint32_t isz, uint32_t *lo, uint32_t *hi) {
	uint32_t low = 0xffffffffu, top = 0;
	if (isz == 2) {
		const uint16_t *p = idx;
		uint32_t l = 0xffff, t = 0;
		for (uint32_t i = 0; i < n; i++) {
			uint32_t x = p[i];
			l = x < l ? x : l;
			t = x > t ? x : t;
		}
		low = l;
		top = t;
	} else if (isz == 4) {
		const uint32_t *p = idx;
		for (uint32_t i = 0; i < n; i++) {
			uint32_t x = p[i];
			low = x < low ? x : low;
			top = x > top ? x : top;
		}
	} else {
		const uint8_t *p = idx;
		uint32_t l = 0xff, t = 0;
		for (uint32_t i = 0; i < n; i++) {
			uint32_t x = p[i];
			l = x < l ? x : l;
			t = x > t ? x : t;
		}
		low = l;
		top = t;
	}
	*lo = n ? low : 0;
	*hi = top;
}

/* Index ranges of element buffer pieces, remembered per buffer version. */
#define RC_SLOTS 4096
typedef struct {
	uint32_t id, gen, off, count, isz, low, top;
} rc_t;
static rc_t rcache[RC_SLOTS];

static void gt_buffer_range(const ebuf_t *e, uint32_t off, uint32_t count, uint32_t isz, uint32_t *lo, uint32_t *hi) {
	uint32_t h = ((e->id >> 3) ^ (off * 2654435761u) ^ (count * 40503u) ^ isz) & (RC_SLOTS - 1);
	rc_t *r = &rcache[h];
	if (r->id == e->id && r->gen == e->gen && r->off == off && r->count == count && r->isz == isz) {
		st.range_hits++;
		*lo = r->low;
		*hi = r->top;
		return;
	}
	gt_scan(e->data + off, count, isz, lo, hi);
	st.range_scans++;
	r->id = e->id;
	r->gen = e->gen;
	r->off = off;
	r->count = count;
	r->isz = isz;
	r->low = *lo;
	r->top = *hi;
}

typedef struct {
	uint32_t lo, hi;           /* game addresses */
	uint32_t dst;              /* where the copy goes (offset in the command data) */
} region_t;

static int gt_regions(uint32_t client, uint32_t first, uint32_t end, region_t *rg, uint32_t *total) {
	int n = 0;
	for (uint32_t i = 0; i < GS_ATTRIBS; i++) {
		if (!(client & (1u << i)))
			continue;
		const gs_attr_t *a = &gs.attr[i];
		uint64_t lo = (uint64_t)a->ptr + (uint64_t)first * a->stride;
		uint64_t hi = (uint64_t)a->ptr + (uint64_t)end * a->stride;
		if (hi - lo > GT_MAX_DRAW || hi > 0xffffffffull)
			return -1;
		/* insert sorted by lo */
		int k = n++;
		while (k > 0 && rg[k - 1].lo > lo) {
			rg[k] = rg[k - 1];
			k--;
		}
		rg[k].lo = (uint32_t)lo;
		rg[k].hi = (uint32_t)hi;
	}
	/* merge what overlaps or nearly touches */
	int m = 0;
	for (int i = 0; i < n; i++) {
		if (m > 0 && rg[i].lo <= rg[m - 1].hi + 64) {
			if (rg[i].hi > rg[m - 1].hi)
				rg[m - 1].hi = rg[i].hi;
		} else {
			rg[m++] = rg[i];
		}
	}
	uint32_t t = 0;
	for (int i = 0; i < m; i++) {
		rg[i].dst = t;
		t += (rg[i].hi - rg[i].lo + 15) & ~15u;
		if (t > GT_MAX_DRAW)
			return -1;
	}
	*total = t;
	return m;
}

/* The attributes a draw reads and which of them come from client memory;
 * 0 when the draw cannot go through the queue. */
static int gt_draw_attrs(uint32_t *client_out) {
	if (gt_draws_direct) {
		st.fb_doubt++;
		return 0;
	}
	uint32_t prog = gs.program;
	if (prog == 0) {
		st.fb_ffp++;
		return 0;
	}
	if (prog > PM_MAX || !pm_known[prog]) {
		st.fb_prog++;
		return 0;
	}
	uint32_t used = gs.enabled & pm_mask[prog];
	uint32_t client = 0;
	for (uint32_t i = 0; i < GS_ATTRIBS; i++) {
		if (!(used & (1u << i)))
			continue;
		const gs_attr_t *a = &gs.attr[i];
		if (!a->cfg_known || !a->vbo_known) {
			st.fb_unknown++;
			return 0;
		}
		if (!a->vbo) {
			if (a->ptr < 0x10000) {
				/* no address the game's memory can have (a buffer offset with
				 * no buffer bound?): vitaGL sees it as it is, on this thread */
				st.fb_null++;
				return 0;
			}
			client |= 1u << i;
		}
	}
	*client_out = client;
	return 1;
}

static uint32_t gt_copy_regions(uint32_t client, uint32_t first, const region_t *rg, int nrg, uint8_t *base,
                                uint32_t *sw) {
	for (int r = 0; r < nrg; r++)
		memcpy(base + rg[r].dst, (const void *)(uintptr_t)rg[r].lo, rg[r].hi - rg[r].lo);
	uint32_t n = 0;
	for (uint32_t i = 0; i < GS_ATTRIBS; i++) {
		if (!(client & (1u << i)))
			continue;
		const gs_attr_t *a = &gs.attr[i];
		/* the region holding the attribute's first byte read (sorted, apart) */
		uint32_t lo = a->ptr + first * a->stride;
		int r = 0;
		while (r < nrg - 1 && lo >= rg[r + 1].lo)
			r++;
		sw[n * 3] = i;
		sw[n * 3 + 1] = (uint32_t)(uintptr_t)(base + rg[r].dst) + (a->ptr - rg[r].lo);
		sw[n * 3 + 2] = a->ptr;
		n++;
	}
	return n;
}

int gtq_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
	if (!GT_MINE())
		return 0;
	uint32_t client = 0;
	if (first < 0)
		return 0;                       /* vitaGL would read before the arrays: as before, here */
	if (count > 0 && !gt_draw_attrs(&client))
		return 0;
	region_t rg[GS_ATTRIBS];
	int nrg = 0;
	uint32_t data = 0, nsw = 0;
	for (uint32_t i = 0; i < GS_ATTRIBS; i++)
		nsw += (client >> i) & 1;
	if (client) {
		nrg = gt_regions(client, (uint32_t)first, (uint32_t)first + (uint32_t)count, rg, &data);
		if (nrg < 0) {
			st.fb_big++;
			return 0;
		}
	}
	uint32_t fixed = 4 + nsw * 3;
	uint32_t *q = gt_put_data(GLI_glDrawArrays, fixed + 4, data);   /* +4: room to align the data to 16 */
	if (!q) {
		st.fb_big++;
		return 0;
	}
	q[0] = mode;
	q[1] = (uint32_t)first;
	q[2] = (uint32_t)count;
	q[3] = nsw;
	if (client) {
		uint8_t *base = (uint8_t *)(((uintptr_t)(q + fixed) + 15) & ~(uintptr_t)15);
		gt_copy_regions(client, (uint32_t)first, rg, nrg, base, q + 4);
		st.draws_copied++;
		st.draw_copy_bytes += data;
	} else {
		st.draws_plain++;
	}
	gt_publish();
	return 1;
}

int gtq_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
	if (!GT_MINE())
		return 0;
	uint32_t isz = type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_BYTE ? 1 : 0;
	uint32_t client = 0, idx_bytes = 0, low = 0, top = 0;
	int hint = 0;
	const uint8_t *idx_src = NULL;
	if (isz && count > 0) {
		if (!gt_draw_attrs(&client))
			return 0;
		if (!gs.elem_buf) {
			if (!indices) {
				st.fb_null++;
				return 0;
			}
			idx_src = indices;
			idx_bytes = (uint32_t)count * isz;
			if (idx_bytes > GT_MAX_DRAW) {
				st.fb_big++;
				return 0;
			}
			if (client)
				gt_scan(idx_src, (uint32_t)count, isz, &low, &top);
		} else if (client) {
			const ebuf_t *e = eb_find(gs.elem_buf);
			uint32_t off = (uint32_t)(uintptr_t)indices;
			if (!e || !e->data || off + (uint64_t)count * isz > e->size || (isz > 1 && (off & (isz - 1)))) {
				st.fb_noebuf++;
				return 0;
			}
			gt_buffer_range(e, off, (uint32_t)count, isz, &low, &top);
		}
		hint = client != 0;
	}
	region_t rg[GS_ATTRIBS];
	int nrg = 0;
	uint32_t data = 0, nsw = 0;
	for (uint32_t i = 0; i < GS_ATTRIBS; i++)
		nsw += (client >> i) & 1;
	uint32_t rlow = vgl_je_range_copy ? (low & ~3u) : 0;
	if (client) {
		nrg = gt_regions(client, rlow, top + 1, rg, &data);
		if (nrg < 0) {
			st.fb_big++;
			return 0;
		}
	}
	uint32_t fixed = 8 + nsw * 3;
	uint32_t idx_space = (idx_bytes + 15) & ~15u;
	uint32_t *q = gt_put_data(GLI_glDrawElements, fixed + 4, idx_space + data);
	if (!q) {
		st.fb_big++;
		return 0;
	}
	uint8_t *base = (uint8_t *)(((uintptr_t)(q + fixed) + 15) & ~(uintptr_t)15);
	q[0] = mode;
	q[1] = (uint32_t)count;
	q[2] = type;
	if (idx_src) {
		memcpy(base, idx_src, idx_bytes);
		q[3] = (uint32_t)(uintptr_t)base;
		st.index_copy_bytes += idx_bytes;
	} else {
		q[3] = (uint32_t)(uintptr_t)indices;
	}
	q[4] = hint;
	q[5] = low;
	q[6] = top;
	q[7] = nsw;
	if (client) {
		gt_copy_regions(client, rlow, rg, nrg, base + idx_space, q + 8);
		st.draws_copied++;
		st.draws_hinted += hint;
		st.draw_copy_bytes += data;
	} else {
		st.draws_plain++;
	}
	gt_publish();
	return 1;
}

/* ------------------------------------------------------------------ */
/* The GL thread                                                       */
/* ------------------------------------------------------------------ */

/* GL thread: draws a queued draw with its attributes pointed at the copies. */
static void gt_run_draw(uint32_t op, const uint32_t *q) {
	uint32_t nsw = op == GLI_glDrawArrays ? q[3] : q[7];
	const uint32_t *sw = q + (op == GLI_glDrawArrays ? 4 : 8);
	uint32_t old[GS_ATTRIBS];
	if (nsw > GS_ATTRIBS)
		nsw = GS_ATTRIBS;
	for (uint32_t k = 0; k < nsw; k++) {
		old[k] = vgl_je_attrib_offset_swap(sw[k * 3], sw[k * 3 + 1]);
		if (old[k] != sw[k * 3 + 2]) {
			static unsigned logged;
			st.ptr_mismatch++;
			gt_draws_direct = 1;
			if (logged < 8) {
				logged++;
				log_printf("[glthread] attribute %u: vitaGL has 0x%08x, the copy 0x%08x (draw %s)", sw[k * 3], old[k],
				           sw[k * 3 + 2], gl_fn_name(op));
			}
		}
	}
	if (op == GLI_glDrawArrays) {
		REAL(glDrawArrays)((GLenum)q[0], (GLint)q[1], (GLsizei)q[2]);
	} else {
		if (q[4])
			vgl_je_draw_hint(GL_TRUE, q[5], q[6]);
		REAL(glDrawElements)((GLenum)q[0], (GLsizei)q[1], (GLenum)q[2], (const GLvoid *)(uintptr_t)q[3]);
		if (q[4])
			vgl_je_draw_hint(GL_FALSE, 0, 0);
	}
	for (uint32_t k = nsw; k > 0; k--)
		vgl_je_attrib_offset_swap(sw[(k - 1) * 3], old[k - 1]);
}

static int gt_exec_custom(uint32_t op, const uint32_t *q) {
	switch (op) {
	case GLI_glUniform1fv:
		REAL(glUniform1fv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLfloat *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform2fv:
		REAL(glUniform2fv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLfloat *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform3fv:
		REAL(glUniform3fv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLfloat *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform4fv:
		REAL(glUniform4fv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLfloat *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform1iv:
		REAL(glUniform1iv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLint *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform2iv:
		REAL(glUniform2iv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLint *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform3iv:
		REAL(glUniform3iv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLint *)(q + 3) : NULL);
		return 1;
	case GLI_glUniform4iv:
		REAL(glUniform4iv)((GLint)q[0], (GLsizei)q[1], q[2] ? (const GLint *)(q + 3) : NULL);
		return 1;
	case GLI_glUniformMatrix2fv:
		REAL(glUniformMatrix2fv)((GLint)q[0], (GLsizei)q[1], (GLboolean)q[2], q[3] ? (const GLfloat *)(q + 4) : NULL);
		return 1;
	case GLI_glUniformMatrix3fv:
		REAL(glUniformMatrix3fv)((GLint)q[0], (GLsizei)q[1], (GLboolean)q[2], q[3] ? (const GLfloat *)(q + 4) : NULL);
		return 1;
	case GLI_glUniformMatrix4fv:
		REAL(glUniformMatrix4fv)((GLint)q[0], (GLsizei)q[1], (GLboolean)q[2], q[3] ? (const GLfloat *)(q + 4) : NULL);
		return 1;
	case GLI_glVertexAttrib1fv:
		REAL(glVertexAttrib1fv)(q[0], (const GLfloat *)(q + 1));
		return 1;
	case GLI_glVertexAttrib2fv:
		REAL(glVertexAttrib2fv)(q[0], (const GLfloat *)(q + 1));
		return 1;
	case GLI_glVertexAttrib3fv:
		REAL(glVertexAttrib3fv)(q[0], (const GLfloat *)(q + 1));
		return 1;
	case GLI_glVertexAttrib4fv:
		REAL(glVertexAttrib4fv)(q[0], (const GLfloat *)(q + 1));
		return 1;
	case GLI_glBufferData:
		REAL(glBufferData)((GLenum)q[0], (GLsizei)q[1], q[3] ? (const GLvoid *)(q + 4) : NULL, (GLenum)q[2]);
		return 1;
	case GLI_glBufferSubData:
		REAL(glBufferSubData)((GLenum)q[0], (GLintptr)q[1], (GLsizeiptr)q[2], (const void *)(q + 3));
		return 1;
	case GLI_glTexImage2D:
		REAL(glTexImage2D)((GLenum)q[0], (GLint)q[1], (GLint)q[2], (GLsizei)q[3], (GLsizei)q[4], (GLint)q[5],
		                   (GLenum)q[6], (GLenum)q[7], q[8] ? (const GLvoid *)(q + 9) : NULL);
		return 1;
	case GLI_glTexSubImage2D:
		REAL(glTexSubImage2D)((GLenum)q[0], (GLint)q[1], (GLint)q[2], (GLint)q[3], (GLsizei)q[4], (GLsizei)q[5],
		                      (GLenum)q[6], (GLenum)q[7], q[8] ? (const GLvoid *)(q + 9) : NULL);
		return 1;
	case GLI_glDeleteTextures:
		REAL(glDeleteTextures)((GLsizei)q[0], (const GLuint *)(q + 1));
		return 1;
	case GLI_glDrawArrays:
	case GLI_glDrawElements:
		gt_run_draw(op, q);
		return 1;
	}
	return 0;
}

static void gt_exec(uint32_t op, const uint32_t *q) {
	if (op < GL_NUM_FUNCS) {
		gt_cur_fn = (uint16_t)op;
		if (!gt_exec_custom(op, q) && !gt_exec_generated(op, q))
			log_printf("[glthread] op %u (%s) has no runner", op, gl_fn_name(op));
		return;
	}
	switch (op) {
	case GT_OP_SWAP:
		gt_cur_fn = GT_FN_SWAP;
		vglSwapBuffers(GL_FALSE);
		__atomic_store_n(&sh.frames_done, sh.frames_done + 1, __ATOMIC_SEQ_CST);
		gt_wake_game();
		return;
	case GT_OP_CALL:
		gt_cur_fn = GT_FN_CALL;
		((void (*)(void *))(uintptr_t)q[0])((void *)(uintptr_t)q[1]);
		return;
	case GT_OP_CHECK:
		gt_cur_fn = GT_FN_CHECK;
		gs_run_check(q);
		return;
	case GT_OP_D3D:
		gt_cur_fn = GT_FN_D3D;
		d3dq_run(q);
		gt_cur_fn = GT_FN_D3D;
		return;
	case GT_OP_D3D_WAIT:
		gt_cur_fn = GT_FN_D3D;
		d3dq_run_wait(q);
		gt_cur_fn = GT_FN_D3D;
		return;
	case GT_OP_VSC:
		gt_cur_fn = GLI_glUniform4fv;
		gl_vsc_upload_packed((int)q[0], (int)q[1], (const float *)(q + 3));
		return;
	case GT_OP_DELBUF: {
		gt_cur_fn = GLI_glDeleteBuffers;
		GLuint id = q[0];
		glDeleteBuffers(1, &id);
		return;
	}
	default:
		log_printf("[glthread] unknown op %u", op);
		return;
	}
}

static void gt_thread(void *arg) {
	(void)arg;
	gt_gl_tid = plat_thread_id();
	__atomic_store_n(&gt_gl_tp, gt_tp(), __ATOMIC_SEQ_CST);
	uint32_t r = 0, n = 0;
	for (;;) {
		uint32_t w = __atomic_load_n(&sh.wtotal, __ATOMIC_ACQUIRE);
		if (r == w) {
			/* nothing to run: say so, spin a little, then sleep */
			gt_cur_fn = GT_FN_IDLE;
			__atomic_store_n(&sh.rtotal, r, __ATOMIC_SEQ_CST);
			gt_wake_game();
			uint64_t t0 = plat_time_us();
			for (;;) {
				for (uint32_t i = 0; i < 64; i++) {
					w = __atomic_load_n(&sh.wtotal, __ATOMIC_ACQUIRE);
					if (w != r)
						break;
					gt_relax();
				}
				if (w != r || plat_time_us() - t0 > GT_GL_SPIN_US)
					break;
			}
			if (w != r)
				continue;
			__atomic_store_n(&sh.gl_sleeping, 1, __ATOMIC_SEQ_CST);
			w = __atomic_load_n(&sh.wtotal, __ATOMIC_SEQ_CST);
			if (w == r) {
				st.gl_sleeps++;
				plat_signal_wait(&gl_wake, 5000);
			}
			__atomic_store_n(&sh.gl_sleeping, 0, __ATOMIC_SEQ_CST);
			continue;
		}
		while (r != w) {
			const uint32_t *c = (const uint32_t *)(gt_p.ring + (r & gt_p.mask));
			uint32_t hdr = c[0];
			uint32_t op = hdr >> GT_OP_SHIFT;
			if (op != GT_OP_WRAP)
				gt_exec(op, c + 1);
			r += ((hdr & GT_WORDS_MASK) + 1) << 2;
			if (++n >= 16 || sh.game_sleeping) {
				n = 0;
				__atomic_store_n(&sh.rtotal, r, __ATOMIC_SEQ_CST);
				gt_wake_game();
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* Start-up, frames, the loader's own GL work                           */
/* ------------------------------------------------------------------ */

void gt_init(void) {
#ifdef JE_STOCK_VITAGL
	log_printf("[glthread] off: the boot test's stock vitaGL lacks what it needs");
	return;
#endif
	gt_cfg = cfg_get_int("GLThread", 1) ? 1 : 0;
	gt_answers = cfg_get_int("GLThreadAnswers", 1) ? 1 : 0;
	if (!gt_cfg) {
		log_printf("[glthread] off (GLThread=0): GL calls run on the game thread");
		return;
	}
	if (!gl_threadable()) {
		gt_cfg = 0;
		return;
	}
	plat_trial_found(GT_TRIAL_PATH); /* consume a marker from an earlier build */
	log_printf("[glthread] on: GL calls go to a thread of their own from the first frame on%s",
	           gt_answers ? "" : " (state queries asked of vitaGL, GLThreadAnswers=0)");
}

static void *gt_resolve(const char *name) {
	void *fn = gl_real_fn(name);
	if (!fn)
		log_printf("[glthread] no %s", name);
	return fn;
}

void gt_start(void) {
	static int started;
	if (!gt_cfg || gt_on || started)
		return;
	started = 1;
	if (!gl_threadable()) {
		gt_cfg = 0;
		return;
	}
	r_GetIntegerv = gt_resolve("glGetIntegerv");
	r_GetFloatv = gt_resolve("glGetFloatv");
	r_IsEnabled = gt_resolve("glIsEnabled");
	r_GetVertexAttribiv = gt_resolve("glGetVertexAttribiv");
	r_GetVertexAttribPointerv = gt_resolve("glGetVertexAttribPointerv");
	r_ActiveTexture = gt_resolve("glActiveTexture");
	if (!r_GetIntegerv || !r_GetFloatv || !r_IsEnabled || !r_GetVertexAttribiv || !r_GetVertexAttribPointerv ||
	    !r_ActiveTexture) {
		gt_cfg = 0;
		return;
	}
	gt_p.ring = memalign(64, GT_RING_SIZE);
	if (!gt_p.ring) {
		log_printf("[glthread] no memory for the queue (%u KB): off", GT_RING_SIZE >> 10);
		gt_cfg = 0;
		return;
	}
	gt_p.mask = GT_RING_SIZE - 1;
	gt_p.wtotal = 0;
	gt_p.batch = 0;
	gt_p.room = GT_RING_SIZE;
	if (plat_signal_init(&gl_wake, "je_gt_gl") != 0 || plat_signal_init(&game_wake, "je_gt_game") != 0) {
		log_printf("[glthread] no semaphores: off");
		gt_cfg = 0;
		return;
	}
	gs_refresh(1);
	gt_game_tp = gt_tp();
	if (vgl_je_vcache_on) {
		vgl_je_vcache_on = 0;
		log_printf("[glthread] VertexCache off: the GL thread copies client vertex data to new places every frame");
	}
	/* D3DThread: the D3D layer (shader translation and compiles too) runs
	 * here, with a stack as big as the game thread's */
	uint32_t stack = d3dq_wanted() ? 0x400000 : 0x40000;
	/* a POSIX thread: with D3DThread the game's own code runs here, and some
	 * of it waits on pthread condition variables (v0.1.38 crashed there) */
	int ok = plat_pthread_start("je_glthread", gt_thread, NULL, stack, 1) == 0;
	if (!ok && stack > 0x40000) {
		log_printf("[glthread] no %u KB stack for the GL thread: 256 KB, and D3DThread stays off", stack >> 10);
		stack = 0x40000;
		ok = plat_pthread_start("je_glthread", gt_thread, NULL, stack, 1) == 0;
	}
	gt_gl_big_stack = ok && stack > 0x40000;
	if (!ok) {
		log_printf("[glthread] the thread did not start: off");
		gt_cfg = 0;
		return;
	}
	gt_start_frame = gl_frame_number();
	__atomic_store_n(&gt_on, 1, __ATOMIC_SEQ_CST);
	log_printf("[glthread] started at frame %u: %u KB queue, %u element buffers kept (%u KB)", gt_start_frame,
	           GT_RING_SIZE >> 10, st.ebuf_count, st.ebuf_bytes >> 10);
}

void gt_swap(void) {
	uint32_t *q = gt_put_data(GT_OP_SWAP, 0, 0);
	(void)q;
	frames_queued++;
	gt_publish();
	if (gt_draws_direct && !gt_d3d) {
		/* the state copy was wrong about what draws copy: every draw would
		 * wait for the GL thread; the game thread takes GL back instead */
		gt_sync_inner(SYNC_LOADER);
		__atomic_store_n(&gt_on, 0, __ATOMIC_SEQ_CST);
		gt_cfg = 0;
		log_printf("[glthread] stopped at frame %u: GL calls run on the game thread again (the state copy was "
		           "wrong about what draws read; see the lines above)", gl_frame_number());
		return;
	}
	/* the GL thread may finish this frame while the game makes the next one */
	uint32_t want = frames_queued - 1;
	if ((int32_t)(__atomic_load_n(&sh.frames_done, __ATOMIC_ACQUIRE) - want) < 0) {
		uint64_t t0 = plat_time_us();
		uint8_t phase = g_phase;
		g_phase = PH_GLWAIT;
		gt_wait(2, want);
		g_phase = phase;
		st.pace_waits++;
		st.pace_us += (uint32_t)(plat_time_us() - t0);
	}
}

void gt_call(void (*fn)(void *), void *arg) {
	if (!gt_on || !GT_MINE()) {
		fn(arg);
		return;
	}
	uint32_t *q = gt_put_data(GT_OP_CALL, 2, 0);
	q[0] = (uint32_t)(uintptr_t)fn;
	q[1] = (uint32_t)(uintptr_t)arg;
	gt_publish();
}

/* ---- D3DThread (d3dq.c) ---- */

uint32_t *gt_d3d_put(uint32_t words, uint32_t data_bytes) {
	return gt_put_data(GT_OP_D3D, words, data_bytes);
}

void gt_d3d_call_wait(const void *req) {
	uint32_t *q = gt_put_data(GT_OP_D3D_WAIT, 1, 0);
	q[0] = (uint32_t)(uintptr_t)req;
	gt_sync_inner(SYNC_D3D);
}

void gt_d3d_presented(void) {
	frames_queued++;
	gt_publish();
	uint32_t want = frames_queued - 1;
	if ((int32_t)(__atomic_load_n(&sh.frames_done, __ATOMIC_ACQUIRE) - want) < 0) {
		uint64_t t0 = plat_time_us();
		uint8_t phase = g_phase;
		g_phase = PH_GLWAIT;
		gt_wait(2, want);
		g_phase = phase;
		st.pace_waits++;
		st.pace_us += (uint32_t)(plat_time_us() - t0);
	}
}

void gt_d3d_swapped(void) {
	__atomic_store_n(&sh.frames_done, sh.frames_done + 1, __ATOMIC_SEQ_CST);
	gt_wake_game();
}

void gt_d3d_begin(void) {
	__atomic_store_n(&gt_d3d, 1, __ATOMIC_SEQ_CST);
}

void gt_d3d_drain(uint32_t gli) {
	if (GT_MINE()) {
		gt_sync_inner(gli);
		return;
	}
	/* another thread: what the game thread has handed on runs first */
	gt_foreign(gli);
	uint32_t w = __atomic_load_n(&sh.wtotal, __ATOMIC_ACQUIRE);
	while ((int32_t)(__atomic_load_n(&sh.rtotal, __ATOMIC_ACQUIRE) - w) < 0)
		plat_sleep_us(200);
}

uint32_t gt_d3d_queued_bytes(void) {
	return gt_p.wtotal - __atomic_load_n(&sh.rtotal, __ATOMIC_ACQUIRE);
}

void gt_after(uint32_t gli) {
	if (!GT_MINE() || gli >= GL_NUM_FUNCS)
		return;
	if ((gl_no_refresh[gli >> 5] >> (gli & 31)) & 1)
		return;
	st.refreshes++;
	gs_refresh(gli == GLI_glBindVertexArray || gli == GLI_glDeleteVertexArrays);
}

void gt_unbind_array_buffer(uint32_t id) {
	(void)id;
	if (!gt_on || !GT_MINE() || !*gl_wraps[GLI_glBindBuffer].real) {
		gt_sync_loader("unbind");
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		if (gt_on && GT_MINE())
			gts_glBindBuffer(GL_ARRAY_BUFFER, 0);
		return;
	}
	uint32_t *q = gt_put_data(GLI_glBindBuffer, 2, 0);
	q[0] = GL_ARRAY_BUFFER;
	q[1] = 0;
	gt_commit();
	gts_glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void gt_delete_buffer(uint32_t id) {
	if (!gt_on || !GT_MINE()) {
		GLuint b = id;
		glDeleteBuffers(1, &b);
		return;
	}
	uint32_t *q = gt_put_data(GT_OP_DELBUF, 1, 0);
	q[0] = id;
	gt_commit();
}

/* ------------------------------------------------------------------ */
/* Reports and trouble                                                 */
/* ------------------------------------------------------------------ */

int gt_report(char *out, int size) {
	if (!gt_on || size <= 0)
		return 0;
	st.cmds = gt_p.count;
	st.wtotal = gt_p.wtotal;
	uint32_t cmds = st.cmds - st_prev.cmds;
	uint32_t queued_kb = (st.wtotal - st_prev.wtotal) >> 10;
	uint32_t syncs = st.syncs - st_prev.syncs;
	uint32_t refreshes = st.refreshes - st_prev.refreshes;
	uint32_t pace = st.pace_waits - st_prev.pace_waits;
	uint32_t pace_ms = (st.pace_us - st_prev.pace_us) / 1000;
	uint32_t sync_ms = (st.sync_us - st_prev.sync_us) / 1000;
	uint32_t data_kb = (uint32_t)((st.data_bytes - st_prev.data_bytes) >> 10);
	uint32_t copy_kb = (uint32_t)((st.draw_copy_bytes - st_prev.draw_copy_bytes) >> 10);
	uint32_t idx_kb = (uint32_t)((st.index_copy_bytes - st_prev.index_copy_bytes) >> 10);
	uint32_t plain = st.draws_plain - st_prev.draws_plain, copied = st.draws_copied - st_prev.draws_copied;
	uint32_t answers = st.answers - st_prev.answers, validations = st.validations - st_prev.validations;
	uint32_t checks = st.checks_done - st_prev.checks_done, wrong = st.checks_wrong;
	uint32_t fb = (st.fb_prog + st.fb_unknown + st.fb_noebuf + st.fb_big + st.fb_ffp + st.fb_null + st.fb_doubt) -
	              (st_prev.fb_prog + st_prev.fb_unknown + st_prev.fb_noebuf + st_prev.fb_big + st_prev.fb_ffp +
	               st_prev.fb_null + st_prev.fb_doubt);
	int n = snprintf(out, size,
	                 "%u calls queued (%u KB; copied data %u KB, of it vertices %u KB, indices %u KB) | draws: %u as "
	                 "they are, %u with copied vertices, %u run on the game thread | %u waits for the GL thread (%u ms, "
	                 "longest %u us), %u frame waits (%u ms), %u state reads | answers: %u from the copy, %u compared, "
	                 "%u checked (%u wrong in all)",
	                 cmds, queued_kb, data_kb, copy_kb, idx_kb, plain, copied, fb, syncs, sync_ms, st.sync_us_max, pace,
	                 pace_ms, refreshes, answers, validations, checks, wrong);
	/* the functions that waited most */
	if (n < size && syncs) {
		int listed = 0;
		uint32_t shown[GL_NUM_FUNCS + 4];
		memcpy(shown, sync_by, sizeof(shown));
		for (int k = 0; k < 5; k++) {
			int best = -1;
			for (int i = 0; i < GL_NUM_FUNCS + 4; i++)
				if (shown[i] && (best < 0 || shown[i] > shown[best]))
					best = i;
			if (best < 0)
				break;
			const char *name = best < GL_NUM_FUNCS ? gl_fn_name(best) : best == SYNC_D3D ? "D3D calls" : "loader";
			n += snprintf(out + n, size - n, "%s%s %u", listed ? ", " : " | waits by ", name, shown[best]);
			shown[best] = 0;
			listed++;
			if (n >= size)
				break;
		}
		memset(sync_by, 0, sizeof(sync_by));
	}
	if (n < size && fb)
		n += snprintf(out + n, size - n, " | draws on the game thread for: program %u, unknown attribute %u, "
		              "index data %u, size %u, no program %u, null %u, copy in doubt %u", st.fb_prog - st_prev.fb_prog,
		              st.fb_unknown - st_prev.fb_unknown, st.fb_noebuf - st_prev.fb_noebuf, st.fb_big - st_prev.fb_big,
		              st.fb_ffp - st_prev.fb_ffp, st.fb_null - st_prev.fb_null, st.fb_doubt - st_prev.fb_doubt);
	if (n < size && (st.ptr_mismatch || vgl_je_stat_hint_wrong))
		n += snprintf(out + n, size - n, " | MISMATCH: attribute %u, index range %u of %u checked", st.ptr_mismatch,
		              vgl_je_stat_hint_wrong, vgl_je_stat_hint_checks);
	if (n < size && st.vsc_packed != st_prev.vsc_packed)
		n += snprintf(out + n, size - n, " | vertex constants: %u uploads queued packed (%u KB less to copy)",
		              st.vsc_packed - st_prev.vsc_packed, (uint32_t)((st.vsc_saved - st_prev.vsc_saved) >> 10));
	if (n < size && st.foreign)
		n += snprintf(out + n, size - n, " | %u calls from other threads", st.foreign);
	st_prev = st;
	st_prev.sync_us_max = 0;
	st.sync_us_max = 0;
	return n < size ? n : size - 1;
}

static void gt_state_line(const char *why) {
	log_printf("[glthread] %s: queue %u bytes written, %u run, GL thread in %s (%s), frames %u queued, %u done%s",
	           why, gt_p.wtotal, sh.rtotal, gt_cur_fn == GT_FN_IDLE ? "nothing" :
	           gt_cur_fn == GT_FN_SWAP ? "a swap" : gt_cur_fn < GL_NUM_FUNCS ? gl_fn_name(gt_cur_fn) : "its own work",
	           sh.gl_sleeping ? "sleeping" : "awake", frames_queued, sh.frames_done,
	           sh.game_sleeping ? ", the game thread waits for it" : "");
}

void gt_crash_note(void) {
	if (!gt_on)
		return;
	gt_state_line("crash");
}

void gt_hang_note(unsigned secs) {
	(void)secs;
	if (gt_on)
		gt_state_line("no progress");
}
