#define _GNU_SOURCE
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <vitaGL.h>

#include "config.h"
#include "gl_glue.h"
#include "glthread.h"
#include "log.h"
#include "plat.h"
#include "prof.h"
#include "usercfg.h"
#include "vitagl_je.h"

/* ------------------------------------------------------------------ */
/* Loader stand-ins                                                    */
/* ------------------------------------------------------------------ */

static int opt_threaded, opt_jitter, opt_verbose;
static uint32_t frame_no;
volatile uint8_t g_phase;
volatile uint16_t g_glfn;
volatile uint8_t vgl_je_stage;
unsigned char vgl_je_range_copy = 1, vgl_je_vcache_on = 0;
uint32_t vgl_je_stat_hint_used, vgl_je_stat_hint_checks, vgl_je_stat_hint_wrong;

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t copy_wrong;     /* the GL thread's log said its state copy was wrong */
static volatile uint32_t d3d_lock_wrong; /* d3dq.c: a queued Lock got another pointer */
static volatile uint32_t d3d_rs_flagged; /* d3dq.c: a render state check differed */
void log_printf(const char *fmt, ...) {
	char line[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (strstr(line, "a queued Lock"))
		d3d_lock_wrong++;
	if (strstr(line, "GetRenderState(") && strstr(line, "asked from now on"))
		d3d_rs_flagged++;
	if (strstr(line, "asked of vitaGL from now on") || strstr(line, "draws run on the game thread") ||
	    strstr(line, "vitaGL has 0x"))
		copy_wrong++;
	pthread_mutex_lock(&log_mutex);
	fprintf(stderr, "[log] %s\n", line);
	pthread_mutex_unlock(&log_mutex);
}

int cfg_get_int(const char *key, int def) {
	if (!strcmp(key, "GLThread"))
		return opt_threaded;
	return def;
}

void gl_trace_printf(const char *fmt, ...) { (void)fmt; }
void gl_trace_values(const float *v, int n) { (void)v; (void)n; }
const char *gl_fn_name(unsigned idx) { return idx < GL_NUM_FUNCS ? gl_wraps[idx].name : "?"; }
uint32_t gl_frame_number(void) { return frame_no; }
int gl_threadable(void) { return 1; }

int gl_pixel_size(unsigned format, unsigned type) {
	int comps;
	switch (format) {
	case GL_RED: case GL_ALPHA: case GL_LUMINANCE: comps = 1; break;
	case GL_LUMINANCE_ALPHA: case GL_RG: comps = 2; break;
	case GL_RGB: comps = 3; break;
	case GL_RGBA: case GL_BGRA: comps = 4; break;
	default: comps = 0; break;
	}
	switch (type) {
	case GL_UNSIGNED_BYTE: return comps;
	case GL_FLOAT: return comps * 4;
	case 0x8363: case 0x8033: case 0x8034: return 2;
	default: return 0;
	}
}

uintptr_t gt_host_tp(void) { return (uintptr_t)pthread_self(); }

/* plat */
uint64_t plat_time_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000;
}
static sem_t sems[8];
static int sem_n;
int plat_signal_init(plat_signal_t *s, const char *name) {
	(void)name;
	sem_init(&sems[sem_n], 0, 0);
	s->id = ++sem_n;
	return 0;
}
void plat_signal_raise(plat_signal_t *s) {
	int v = 0;
	sem_getvalue(&sems[s->id - 1], &v);
	if (v == 0)
		sem_post(&sems[s->id - 1]);
}
void plat_signal_wait(plat_signal_t *s, uint32_t timeout_us) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_nsec += (long)(timeout_us % 1000000) * 1000;
	ts.tv_sec += timeout_us / 1000000 + ts.tv_nsec / 1000000000;
	ts.tv_nsec %= 1000000000;
	while (sem_timedwait(&sems[s->id - 1], &ts) != 0 && errno == EINTR)
		;
}
static pid_t gl_tid;
typedef struct { void (*entry)(void *); void *arg; } tramp_t;
static void *tramp(void *p) {
	tramp_t t = *(tramp_t *)p;
	free(p);
	gl_tid = (pid_t)syscall(SYS_gettid);
	t.entry(t.arg);
	return NULL;
}
int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio) {
	(void)name; (void)high_prio;
	/* GTSIM_SMALL_STACK=1: a stack over 256 KB is refused (D3DThread then stays off) */
	if (stack > 0x40000 && getenv("GTSIM_SMALL_STACK"))
		return -1;
	pthread_t th;
	tramp_t *t = malloc(sizeof(*t));
	t->entry = entry;
	t->arg = arg;
	return pthread_create(&th, NULL, tramp, t) == 0 ? 0 : -1;
}
int plat_pthread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio) {
	return plat_thread_start(name, entry, arg, stack, high_prio);
}
int plat_thread_id(void) { return (int)syscall(SYS_gettid); }
int64_t plat_file_size(const char *path) { (void)path; return -1; }
void plat_delete_file(const char *path) { (void)path; }
int plat_trial_found(const char *path) { (void)path; return 0; }
int plat_trial_begin(const char *path) { (void)path; return 0; }
int plat_write_file(const char *path, const void *buf, uint32_t len) { (void)path; (void)buf; (void)len; return 0; }
void plat_sleep_us(uint32_t us) { usleep(us); }
void plat_flush_caches(const void *p, uint32_t n) { (void)p; (void)n; }

/* ------------------------------------------------------------------ */
/* The game's memory                                                   */
/* ------------------------------------------------------------------ */

#define ARENA_LO 0x80000000u
#define ARENA_HI 0xC0000000u
static volatile uint32_t arena_gen = 1;
static volatile uint32_t gl_thread_touches;

static inline uint32_t mix(uint32_t x) {
	x ^= x >> 16;
	x *= 0x7feb352d;
	x ^= x >> 15;
	x *= 0x846ca68b;
	x ^= x >> 16;
	return x;
}

static void fill_page(uint32_t page, uint32_t gen) {
	uint32_t *w = (uint32_t *)(uintptr_t)page;
	/* small values: every word, short and byte read as an index stays below 256 */
	for (uint32_t i = 0; i < 1024; i++)
		w[i] = mix(page + i * 4 + gen * 0x9e3779b9u) & 0xff;
}

static void on_fault(int sig, siginfo_t *si, void *ctx) {
	(void)ctx;
	uint32_t a = (uint32_t)(uintptr_t)si->si_addr;
	if (sig != SIGSEGV || a < ARENA_LO || a >= ARENA_HI) {
		static const char msg[] = "gtsim: fault outside the game's memory\n";
		if (write(2, msg, sizeof(msg) - 1) < 0)
			_exit(3);
		_exit(3);
	}
	if (gl_tid && (pid_t)syscall(SYS_gettid) == gl_tid)
		gl_thread_touches++;
	uint32_t page = a & ~4095u;
	mprotect((void *)(uintptr_t)page, 4096, PROT_READ | PROT_WRITE);
	fill_page(page, arena_gen);
}

static void arena_init(void) {
	void *p = mmap((void *)(uintptr_t)ARENA_LO, ARENA_HI - ARENA_LO, PROT_NONE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (p != (void *)(uintptr_t)ARENA_LO) {
		fprintf(stderr, "gtsim: cannot reserve the game's memory at 0x%08x\n", ARENA_LO);
		exit(2);
	}
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
}

/* After every call that read the game's memory: it all changes. */
static void arena_bump(void) {
	arena_gen++;
	mprotect((void *)(uintptr_t)ARENA_LO, ARENA_HI - ARENA_LO, PROT_NONE);
}

/* ------------------------------------------------------------------ */
/* The model of vitaGL (and of the loader's GL functions)              */
/* ------------------------------------------------------------------ */

static FILE *ev_file;
static volatile int in_gl;
static volatile uint32_t concurrent_gl, hint_bad, calls_total;

#define GLENTER() \
	do { \
		if (__atomic_add_fetch(&in_gl, 1, __ATOMIC_SEQ_CST) != 1) \
			concurrent_gl++; \
		calls_total++; \
		if (opt_jitter && (calls_total % 97) == 0) \
			usleep(30); \
	} while (0)
#define GLLEAVE() __atomic_sub_fetch(&in_gl, 1, __ATOMIC_SEQ_CST)

static void ev(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	vfprintf(ev_file, fmt, ap);
	fputc('\n', ev_file);
	va_end(ap);
}

static uint32_t hash_bytes(const void *p, uint32_t n) {
	const uint8_t *b = p;
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; i++)
		h = (h ^ b[i]) * 16777619u;
	return h ^ n;
}

typedef struct { uint32_t name, size; uint8_t *data; } mbuf_t;
static mbuf_t mbufs[8192];
static mbuf_t *mbuf(uint32_t name, int create) {
	uint32_t h = mix(name) & 8191;
	for (int n = 0; n < 8192; n++) {
		mbuf_t *b = &mbufs[(h + n) & 8191];
		if (b->name == name)
			return b;
		if (b->name == 0) {
			if (!create)
				return NULL;
			b->name = name;
			return b;
		}
	}
	return NULL;
}

static struct {
	uint32_t active, tex2d[16], program, array_buf, elem_buf, fb_write, fb_read;
	int32_t viewport[4], viewport_f[4], scissor[4];
	int scissor_test;
	int blend_on, depth_on, stencil_on, cull_on, polyoff_on;
	uint32_t blend[4];
	uint32_t attr_state;
	struct {
		uint32_t off, vbo, stride;
		uint8_t count, fmt, cur_size;
	} attr[16];
	int unpack_align, unpack_row;
	int hint_on;
	uint32_t hint_low, hint_top;
	uint32_t next_name;
} M = {
	.viewport = { 0, 0, 960, 544 }, .viewport_f = { 0, 0, 960, 544 }, .scissor = { 0, 0, 960, 544 },
	.blend = { GL_ONE, GL_ZERO, GL_ONE, GL_ZERO }, .unpack_align = 4, .next_name = 100,
};

static void model_init(void) {
	for (int i = 0; i < 16; i++) {
		M.attr[i].cur_size = 4;
		M.attr[i].count = 4;
		M.attr[i].fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32;
		M.attr[i].stride = 16;
	}
}

static uint32_t prog_mask(uint32_t prog) {
	return prog ? (0x0fu | (mix(prog) & 0x30u)) : 0;
}

uint32_t vgl_je_program_attr_mask(GLuint prog) { return prog_mask(prog); }
GLint vgl_je_attrib_cur_size(GLuint index) { return index < 16 ? M.attr[index].cur_size : -1; }
uint32_t vgl_je_attrib_offset_swap(GLuint index, uint32_t offset) {
	uint32_t old = M.attr[index].off;
	M.attr[index].off = offset;
	return old;
}
void vgl_je_draw_hint(GLboolean on, uint32_t low, uint32_t top) {
	M.hint_on = on;
	M.hint_low = low;
	M.hint_top = top;
}

void glActiveTexture(GLenum t) {
	GLENTER();
	if (t >= GL_TEXTURE0 && t <= GL_TEXTURE15)
		M.active = t - GL_TEXTURE0;
	/* not logged: the GL thread's state reads switch units and switch back
	 * (the unit shows in BindTexture) */
	GLLEAVE();
}
void glBindTexture(GLenum target, GLuint tex) {
	GLENTER();
	if (tex < 16384 && target == GL_TEXTURE_2D)
		M.tex2d[M.active] = tex;
	ev("BindTexture unit %u %x %u", M.active, target, tex);
	GLLEAVE();
}
void glBindBuffer(GLenum target, GLuint b) {
	GLENTER();
	if (target == GL_ARRAY_BUFFER)
		M.array_buf = b;
	else if (target == GL_ELEMENT_ARRAY_BUFFER)
		M.elem_buf = b;
	ev("BindBuffer %x %u", target, b);
	GLLEAVE();
}
static uint32_t bound(GLenum target) {
	return target == GL_ELEMENT_ARRAY_BUFFER ? M.elem_buf : target == GL_ARRAY_BUFFER ? M.array_buf : 0;
}
void glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum usage) {
	GLENTER();
	mbuf_t *b = bound(target) ? mbuf(bound(target), 1) : NULL;
	if (b) {
		free(b->data);
		b->data = calloc(1, size ? size : 1);
		b->size = size;
		if (data)
			memcpy(b->data, data, size);
	}
	ev("BufferData %x %d %08x %x", target, size, data ? hash_bytes(data, size) : 0, usage);
	GLLEAVE();
}
void glBufferSubData(GLenum target, GLintptr off, GLsizeiptr size, const void *data) {
	GLENTER();
	mbuf_t *b = bound(target) ? mbuf(bound(target), 0) : NULL;
	if (b && data && off >= 0 && size >= 0 && (uint32_t)(off + size) <= b->size)
		memcpy(b->data + off, data, size);
	ev("BufferSubData %x %d %d %08x", target, (int)off, (int)size, data ? hash_bytes(data, size) : 0);
	GLLEAVE();
}
void glDeleteBuffers(GLsizei n, const GLuint *ids) {
	GLENTER();
	for (int i = 0; i < n; i++) {
		mbuf_t *b = mbuf(ids[i], 0);
		if (b) {
			free(b->data);
			b->data = NULL;
			b->size = 0;
		}
		ev("DeleteBuffers %u", ids[i]);
	}
	GLLEAVE();
}
static void cap(GLenum c, int on) {
	switch (c) {
	case GL_SCISSOR_TEST: M.scissor_test = on; break;
	case GL_BLEND: M.blend_on = on; break;
	case GL_DEPTH_TEST: M.depth_on = on; break;
	case GL_STENCIL_TEST: M.stencil_on = on; break;
	case GL_CULL_FACE: M.cull_on = on; break;
	case GL_POLYGON_OFFSET_FILL: M.polyoff_on = on; break;
	}
}
void glEnable(GLenum c) { GLENTER(); cap(c, 1); ev("Enable %x", c); GLLEAVE(); }
void glDisable(GLenum c) { GLENTER(); cap(c, 0); ev("Disable %x", c); GLLEAVE(); }
GLboolean glIsEnabled(GLenum c) {
	GLENTER();
	GLboolean r = 0;
	switch (c) {
	case GL_SCISSOR_TEST: r = M.scissor_test; break;
	case GL_BLEND: r = M.blend_on; break;
	case GL_DEPTH_TEST: r = M.depth_on; break;
	case GL_STENCIL_TEST: r = M.stencil_on; break;
	case GL_CULL_FACE: r = M.cull_on; break;
	case GL_POLYGON_OFFSET_FILL: r = M.polyoff_on; break;
	}
	GLLEAVE();
	return r;
}
void glUseProgram(GLuint p) { GLENTER(); M.program = p; ev("UseProgram %u", p); GLLEAVE(); }
void glLinkProgram(GLuint p) { GLENTER(); ev("LinkProgram %u", p); GLLEAVE(); }

#define UNIF_V(fn, T, N) \
	void fn(GLint loc, GLsizei count, const T *v) { \
		GLENTER(); \
		ev(#fn " %d %d %08x", loc, count, v && count > 0 ? hash_bytes(v, count * N * 4) : 0); \
		GLLEAVE(); \
	}
UNIF_V(glUniform1fv, GLfloat, 1)
UNIF_V(glUniform2fv, GLfloat, 2)
UNIF_V(glUniform3fv, GLfloat, 3)

/* Compacted vertex constants: some locations read 22 of their 200 registers
 * (the loader sends only those, gl_glue.c vsc_upload). */
static uint8_t vsc_reg_of[22];
static int vsc_regs_of(int loc, uint8_t *regs) {
	if (mix((uint32_t)loc) % 3 != 0)
		return 0;
	for (int i = 0; i < 22; i++)
		regs[i] = (uint8_t)(mix((uint32_t)loc * 7 + i) % 200);
	return 22;
}
int gl_vsc_regs(int loc, const uint8_t **regs) {
	int n = vsc_regs_of(loc, vsc_reg_of);
	*regs = vsc_reg_of;
	return n;
}
static void vsc_event(int loc, int count, const float *packed, int n) {
	ev("Uniform4fv-vsc %d %d %08x", loc, count, hash_bytes(packed, n * 16));
}
void gl_vsc_upload_packed(int loc, int count, const float *vals) {
	GLENTER();
	vsc_event(loc, count, vals, 22);
	GLLEAVE();
}
void glUniform4fv(GLint loc, GLsizei count, const GLfloat *v) {
	GLENTER();
	uint8_t regs[22];
	int n = vsc_regs_of(loc, regs);
	if (n && v && count > 0) {
		float packed[22 * 4];
		for (int i = 0; i < n; i++) {
			if (regs[i] < count)
				memcpy(packed + i * 4, v + regs[i] * 4, 16);
			else
				memset(packed + i * 4, 0, 16);
		}
		vsc_event(loc, count, packed, n);
	} else {
		ev("glUniform4fv %d %d %08x", loc, count, v && count > 0 ? hash_bytes(v, count * 16) : 0);
	}
	GLLEAVE();
}
UNIF_V(glUniform1iv, GLint, 1)
UNIF_V(glUniform4iv, GLint, 4)
void glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean t, const GLfloat *v) {
	GLENTER();
	ev("UniformMatrix4fv %d %d %d %08x", loc, count, t, v && count > 0 ? hash_bytes(v, count * 64) : 0);
	GLLEAVE();
}
void glUniform1f(GLint loc, GLfloat a) { GLENTER(); ev("Uniform1f %d %g", loc, (double)a); GLLEAVE(); }
void glUniform4f(GLint loc, GLfloat a, GLfloat b, GLfloat c, GLfloat d) {
	GLENTER();
	ev("Uniform4f %d %g %g %g %g", loc, (double)a, (double)b, (double)c, (double)d);
	GLLEAVE();
}
void glUniform1i(GLint loc, GLint a) { GLENTER(); ev("Uniform1i %d %d", loc, a); GLLEAVE(); }

void glVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
	GLENTER();
	ev("VertexAttribPointer %u %d %x %d %d %p", i, size, type, norm, stride, ptr);
	if (size < 1 || size > 4 || stride < 0 || i >= 16) {
		GLLEAVE();
		return;
	}
	M.attr[i].off = (uint32_t)(uintptr_t)ptr;
	M.attr[i].vbo = M.array_buf;
	uint8_t fmt, bpe;
	switch (type) {
	case GL_HALF_FLOAT: case GL_HALF_FLOAT_OES: fmt = SCE_GXM_ATTRIBUTE_FORMAT_F16; bpe = 2; break;
	case GL_FLOAT: fmt = SCE_GXM_ATTRIBUTE_FORMAT_F32; bpe = 4; break;
	case GL_SHORT: fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_S16N : SCE_GXM_ATTRIBUTE_FORMAT_S16; bpe = 2; break;
	case GL_UNSIGNED_SHORT: fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_U16N : SCE_GXM_ATTRIBUTE_FORMAT_U16; bpe = 2; break;
	case GL_BYTE: fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_S8N : SCE_GXM_ATTRIBUTE_FORMAT_S8; bpe = 1; break;
	case GL_UNSIGNED_BYTE: fmt = norm ? SCE_GXM_ATTRIBUTE_FORMAT_U8N : SCE_GXM_ATTRIBUTE_FORMAT_U8; bpe = 1; break;
	default: GLLEAVE(); return;
	}
	M.attr[i].fmt = fmt;
	M.attr[i].count = size;
	M.attr[i].stride = stride ? stride : bpe * size;
	GLLEAVE();
}
void glEnableVertexAttribArray(GLuint i) { GLENTER(); if (i < 16) M.attr_state |= 1u << i; ev("EnableVAA %u", i); GLLEAVE(); }
void glDisableVertexAttribArray(GLuint i) { GLENTER(); if (i < 16) M.attr_state &= ~(1u << i); ev("DisableVAA %u", i); GLLEAVE(); }
void glVertexAttrib4f(GLuint i, GLfloat a, GLfloat b, GLfloat c, GLfloat d) {
	GLENTER();
	if (i < 16)
		M.attr[i].cur_size = 4;
	ev("VertexAttrib4f %u %g %g %g %g", i, (double)a, (double)b, (double)c, (double)d);
	GLLEAVE();
}
void glVertexAttrib4fv(GLuint i, const GLfloat *v) {
	GLENTER();
	if (i < 16)
		M.attr[i].cur_size = 4;
	ev("VertexAttrib4fv %u %08x", i, hash_bytes(v, 16));
	GLLEAVE();
}

static GLenum fmt_gl(uint8_t f) {
	switch (f) {
	case SCE_GXM_ATTRIBUTE_FORMAT_F16: return GL_HALF_FLOAT;
	case SCE_GXM_ATTRIBUTE_FORMAT_S16: case SCE_GXM_ATTRIBUTE_FORMAT_S16N: return GL_SHORT;
	case SCE_GXM_ATTRIBUTE_FORMAT_U16: case SCE_GXM_ATTRIBUTE_FORMAT_U16N: return GL_UNSIGNED_SHORT;
	case SCE_GXM_ATTRIBUTE_FORMAT_S8: case SCE_GXM_ATTRIBUTE_FORMAT_S8N: return GL_BYTE;
	case SCE_GXM_ATTRIBUTE_FORMAT_U8: case SCE_GXM_ATTRIBUTE_FORMAT_U8N: return GL_UNSIGNED_BYTE;
	default: return GL_FLOAT;
	}
}
void glGetVertexAttribiv(GLuint i, GLenum pname, GLint *p) {
	GLENTER();
	if (i < 16) {
		int en = (M.attr_state >> i) & 1;
		switch (pname) {
		case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: p[0] = en ? (GLint)M.attr[i].vbo : 0; break;
		case GL_VERTEX_ATTRIB_ARRAY_ENABLED: p[0] = en; break;
		case GL_VERTEX_ATTRIB_ARRAY_SIZE: p[0] = en ? M.attr[i].count : M.attr[i].cur_size; break;
		case GL_VERTEX_ATTRIB_ARRAY_STRIDE: p[0] = en ? (GLint)M.attr[i].stride : 0; break;
		case GL_VERTEX_ATTRIB_ARRAY_TYPE: p[0] = en ? (GLint)fmt_gl(M.attr[i].fmt) : GL_FLOAT; break;
		case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED:
			p[0] = en ? (M.attr[i].fmt >= SCE_GXM_ATTRIBUTE_FORMAT_U8N && M.attr[i].fmt <= SCE_GXM_ATTRIBUTE_FORMAT_S16N) : 0;
			break;
		}
	}
	GLLEAVE();
}
void glGetVertexAttribPointerv(GLuint i, GLenum pname, void **p) {
	GLENTER();
	(void)pname;
	if (i < 16)
		p[0] = (void *)(uintptr_t)M.attr[i].off;
	GLLEAVE();
}

/* The client data a draw reads, as vitaGL copies it: [first, end) vertices
 * of every attribute the program reads that is in client memory. */
static void draw_attrs(char *out, int size, uint32_t first, uint32_t end) {
	int n = 0;
	uint32_t used = M.attr_state & prog_mask(M.program);
	for (int i = 0; i < 16 && n < size - 64; i++) {
		if (!(used & (1u << i)))
			continue;
		if (M.attr[i].vbo) {
			n += snprintf(out + n, size - n, " a%d:vbo%u+%u/%u", i, M.attr[i].vbo, M.attr[i].off, M.attr[i].stride);
		} else {
			uint32_t s = M.attr[i].stride;
			const uint8_t *p = (const uint8_t *)(uintptr_t)(M.attr[i].off + first * s);
			n += snprintf(out + n, size - n, " a%d:%08x/%u", i, hash_bytes(p, (end - first) * s), s);
		}
	}
}

static int any_client(void) {
	uint32_t used = M.attr_state & prog_mask(M.program);
	for (int i = 0; i < 16; i++)
		if ((used & (1u << i)) && !M.attr[i].vbo)
			return 1;
	return 0;
}

static void scan(const void *idx, uint32_t n, uint32_t isz, uint32_t *lo, uint32_t *hi) {
	uint32_t l = 0xffffffffu, t = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t x = isz == 2 ? ((const uint16_t *)idx)[i] : isz == 4 ? ((const uint32_t *)idx)[i] : ((const uint8_t *)idx)[i];
		l = x < l ? x : l;
		t = x > t ? x : t;
	}
	*lo = n ? l : 0;
	*hi = t;
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
	GLENTER();
	char attrs[1024] = "";
	uint32_t isz = type == GL_UNSIGNED_SHORT ? 2 : type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_BYTE ? 1 : 0;
	const void *idx = NULL;
	uint32_t ihash = 0;
	if (isz && count > 0) {
		if (M.elem_buf) {
			mbuf_t *b = mbuf(M.elem_buf, 0);
			uint32_t off = (uint32_t)(uintptr_t)indices;
			if (b && b->data && off + count * isz <= b->size)
				idx = b->data + off;
		} else {
			idx = indices;
		}
		if (idx)
			ihash = hash_bytes(idx, count * isz);
		if (any_client()) {
			uint32_t lo = 0, hi = 0;
			if (idx)
				scan(idx, count, isz, &lo, &hi);
			if (M.hint_on) {
				if (M.hint_low != lo || M.hint_top != hi)
					hint_bad++;
				lo = M.hint_low;
				hi = M.hint_top;
			}
			uint32_t rlow = vgl_je_range_copy ? (lo & ~3u) : 0;
			draw_attrs(attrs, sizeof(attrs), rlow, hi + 1);
		}
	}
	ev("DrawElements %x %d %x %s%u idx %08x%s", mode, count, type, M.elem_buf ? "buf+" : "client ",
	   M.elem_buf ? (uint32_t)(uintptr_t)indices : 0, ihash, attrs);
	GLLEAVE();
}
void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
	GLENTER();
	char attrs[1024] = "";
	if (count > 0 && first >= 0)
		draw_attrs(attrs, sizeof(attrs), first, first + count);
	ev("DrawArrays %x %d %d%s", mode, first, count, attrs);
	GLLEAVE();
}

void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
	GLENTER();
	M.viewport_f[0] = x; M.viewport_f[1] = y; M.viewport_f[2] = w; M.viewport_f[3] = h;
	if (w >= 0 && h >= 0) {
		M.viewport[0] = x; M.viewport[1] = y; M.viewport[2] = w; M.viewport[3] = h;
	}
	ev("Viewport %d %d %d %d", x, y, w, h);
	GLLEAVE();
}
void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
	GLENTER();
	M.scissor[0] = x; M.scissor[1] = y; M.scissor[2] = w; M.scissor[3] = h;
	ev("Scissor %d %d %d %d", x, y, w, h);
	GLLEAVE();
}
static int bf_ok(GLenum f) {
	switch (f) {
	case GL_ZERO: case GL_ONE: case GL_SRC_COLOR: case GL_ONE_MINUS_SRC_COLOR: case GL_DST_COLOR:
	case GL_ONE_MINUS_DST_COLOR: case GL_SRC_ALPHA: case GL_ONE_MINUS_SRC_ALPHA: case GL_DST_ALPHA:
	case GL_ONE_MINUS_DST_ALPHA: case GL_SRC_ALPHA_SATURATE:
		return 1;
	}
	return 0;
}
void glBlendFunc(GLenum s, GLenum d) {
	GLENTER();
	ev("BlendFunc %x %x", s, d);
	if (bf_ok(s)) {
		M.blend[0] = M.blend[2] = s;
		if (bf_ok(d))
			M.blend[1] = M.blend[3] = d;
	}
	GLLEAVE();
}
void glBlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da) {
	GLENTER();
	ev("BlendFuncSeparate %x %x %x %x", s, d, sa, da);
	if (bf_ok(s)) {
		M.blend[0] = s;
		if (bf_ok(d)) {
			M.blend[1] = d;
			if (bf_ok(sa)) {
				M.blend[2] = sa;
				if (bf_ok(da))
					M.blend[3] = da;
			}
		}
	}
	GLLEAVE();
}
void glBindFramebuffer(GLenum target, GLuint fb) {
	GLENTER();
	if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
		M.fb_write = fb;
	if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER)
		M.fb_read = fb;
	ev("BindFramebuffer %x %u", target, fb);
	GLLEAVE();
}
void glGetIntegerv(GLenum pname, GLint *d) {
	GLENTER();
	switch (pname) {
	case GL_TEXTURE_BINDING_2D: d[0] = M.tex2d[M.active]; break;
	case GL_ACTIVE_TEXTURE: d[0] = GL_TEXTURE0 + M.active; break;
	case GL_CURRENT_PROGRAM: d[0] = M.program; break;
	case GL_ARRAY_BUFFER_BINDING: d[0] = M.array_buf; break;
	case GL_ELEMENT_ARRAY_BUFFER_BINDING: d[0] = M.elem_buf; break;
	case GL_FRAMEBUFFER_BINDING: d[0] = M.fb_write; break;
	case GL_VIEWPORT: memcpy(d, M.viewport, 16); break;
	case GL_SCISSOR_BOX: memcpy(d, M.scissor, 16); break;
	case GL_SCISSOR_TEST: d[0] = M.scissor_test; break;
	case GL_MAX_VERTEX_ATTRIBS: d[0] = 16; break;
	case GL_BLEND_SRC_RGB: d[0] = M.blend[0]; break;
	case GL_BLEND_DST_RGB: d[0] = M.blend[1]; break;
	case GL_BLEND_SRC_ALPHA: d[0] = M.blend[2]; break;
	case GL_BLEND_DST_ALPHA: d[0] = M.blend[3]; break;
	default: d[0] = 0x1234; break;
	}
	GLLEAVE();
}
void glGetFloatv(GLenum pname, GLfloat *d) {
	GLENTER();
	const int32_t *r = pname == GL_VIEWPORT ? M.viewport_f : pname == GL_SCISSOR_BOX ? M.scissor : NULL;
	for (int i = 0; i < 4; i++)
		d[i] = r ? (GLfloat)r[i] : 0.5f;
	GLLEAVE();
}
void glPixelStorei(GLenum pname, GLint v) {
	GLENTER();
	if (pname == GL_UNPACK_ALIGNMENT)
		M.unpack_align = v;
	else if (pname == GL_UNPACK_ROW_LENGTH)
		M.unpack_row = v;
	ev("PixelStorei %x %d", pname, v);
	GLLEAVE();
}
static uint32_t pix_bytes(GLsizei w, GLsizei h, GLenum f, GLenum t) {
	int bpp = gl_pixel_size(f, t);
	if (w <= 0 || h <= 0 || bpp <= 0)
		return 0;
	uint32_t row = (uint32_t)(M.unpack_row > 0 ? M.unpack_row : w) * bpp;
	row = (row + M.unpack_align - 1) / M.unpack_align * M.unpack_align;
	return row * (h - 1) + w * bpp;
}
void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum f, GLenum t,
                  const GLvoid *px) {
	GLENTER();
	ev("TexImage2D %x %d %d %d %d %d %x %x %08x", target, level, internal, w, h, border, f, t,
	   px ? hash_bytes(px, pix_bytes(w, h, f, t)) : 0);
	GLLEAVE();
}
void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t,
                     const GLvoid *px) {
	GLENTER();
	ev("TexSubImage2D %x %d %d %d %d %d %x %x %08x", target, level, x, y, w, h, f, t,
	   px ? hash_bytes(px, pix_bytes(w, h, f, t)) : 0);
	GLLEAVE();
}
void glDeleteTextures(GLsizei n, const GLuint *ids) {
	GLENTER();
	for (int i = 0; i < n; i++) {
		if (ids[i] > 0 && ids[i] < 16384)
			for (int u = 0; u < 16; u++)
				if (M.tex2d[u] == ids[i])
					M.tex2d[u] = 0;
		ev("DeleteTextures %u", ids[i]);
	}
	GLLEAVE();
}
#define GEN(fn) \
	void fn(GLsizei n, GLuint *out) { \
		GLENTER(); \
		for (int i = 0; i < n; i++) \
			out[i] = M.next_name++; \
		ev(#fn " %d", n); \
		GLLEAVE(); \
	}
GEN(glGenTextures)
GEN(glGenBuffers)
GEN(glGenFramebuffers)
GEN(glGenRenderbuffers)

/* calls whose arguments are all the model records */
#define REC2(fn, T0, T1) void fn(T0 a, T1 b) { GLENTER(); ev(#fn " %d %d", (int)a, (int)b); GLLEAVE(); }
#define REC1(fn, T0) void fn(T0 a) { GLENTER(); ev(#fn " %d", (int)a); GLLEAVE(); }
#define REC3(fn, T0, T1, T2) void fn(T0 a, T1 b, T2 c) { GLENTER(); ev(#fn " %d %d %d", (int)a, (int)b, (int)c); GLLEAVE(); }
#define REC4(fn, T0, T1, T2, T3) \
	void fn(T0 a, T1 b, T2 c, T3 d) { GLENTER(); ev(#fn " %d %d %d %d", (int)a, (int)b, (int)c, (int)d); GLLEAVE(); }
#define REC5(fn, T0, T1, T2, T3, T4) \
	void fn(T0 a, T1 b, T2 c, T3 d, T4 e) { \
		GLENTER(); \
		ev(#fn " %d %d %d %d %d", (int)a, (int)b, (int)c, (int)d, (int)e); \
		GLLEAVE(); \
	}
REC1(glStencilMask, GLuint)
REC3(glStencilOp, GLenum, GLenum, GLenum)
REC3(glStencilFunc, GLenum, GLint, GLuint)
REC1(glDepthMask, GLboolean)
REC4(glFramebufferRenderbuffer, GLenum, GLenum, GLenum, GLuint)
REC5(glFramebufferTexture2D, GLenum, GLenum, GLenum, GLuint, GLint)
REC3(glTexParameteri, GLenum, GLenum, GLint)
REC1(glClear, GLbitfield)
REC1(glClearStencil, GLint)
REC1(glCullFace, GLenum)
REC1(glDepthFunc, GLenum)
REC4(glColorMask, GLboolean, GLboolean, GLboolean, GLboolean)
REC2(glBindRenderbuffer, GLenum, GLuint)
REC4(glRenderbufferStorage, GLenum, GLenum, GLsizei, GLsizei)
void glPolygonOffset(GLfloat a, GLfloat b) { GLENTER(); ev("PolygonOffset %g %g", (double)a, (double)b); GLLEAVE(); }
void glClearDepthf(GLclampf a) { GLENTER(); ev("ClearDepthf %g", (double)a); GLLEAVE(); }
void glClearColor(GLclampf a, GLclampf b, GLclampf c, GLclampf d) {
	GLENTER();
	ev("ClearColor %g %g %g %g", (double)a, (double)b, (double)c, (double)d);
	GLLEAVE();
}
void glDeleteFramebuffers(GLsizei n, const GLuint *ids) {
	GLENTER();
	for (int i = 0; i < n; i++)
		ev("DeleteFramebuffers %u", ids[i]);
	GLLEAVE();
}
void glDeleteRenderbuffers(GLsizei n, const GLuint *ids) {
	GLENTER();
	for (int i = 0; i < n; i++)
		ev("DeleteRenderbuffers %u", ids[i]);
	GLLEAVE();
}
GLint glGetUniformLocation(GLuint prog, const GLchar *name) {
	GLENTER();
	ev("GetUniformLocation %u %s", prog, name);
	GLLEAVE();
	return (GLint)(mix(prog * 31 + hash_bytes(name, strlen(name))) & 0xffff) + 1;
}
void vglSwapBuffers(GLboolean has_commondialog) {
	(void)has_commondialog;
	GLENTER();
	ev("Swap");
	GLLEAVE();
}

/* The model by name: what the wrappers call (gl_real_fn too). */
static const struct { const char *name; void *fn; } model_fns[] = {
#define F(n) { #n, (void *)n }
	F(glActiveTexture), F(glBindTexture), F(glBindBuffer), F(glBufferData), F(glBufferSubData), F(glDeleteBuffers),
	F(glEnable), F(glDisable), F(glIsEnabled), F(glUseProgram), F(glLinkProgram), F(glUniform1fv), F(glUniform2fv),
	F(glUniform3fv), F(glUniform4fv), F(glUniform1iv), F(glUniform4iv), F(glUniformMatrix4fv), F(glUniform1f),
	F(glUniform4f), F(glUniform1i), F(glVertexAttribPointer), F(glEnableVertexAttribArray),
	F(glDisableVertexAttribArray), F(glVertexAttrib4f), F(glVertexAttrib4fv), F(glGetVertexAttribiv),
	F(glGetVertexAttribPointerv), F(glDrawElements), F(glDrawArrays), F(glViewport), F(glScissor), F(glBlendFunc),
	F(glBlendFuncSeparate), F(glBindFramebuffer), F(glGetIntegerv), F(glGetFloatv), F(glPixelStorei),
	F(glTexImage2D), F(glTexSubImage2D), F(glDeleteTextures), F(glGenTextures), F(glGenBuffers),
	F(glGenFramebuffers), F(glGenRenderbuffers), F(glStencilMask), F(glStencilOp), F(glStencilFunc),
	F(glDepthMask), F(glFramebufferRenderbuffer), F(glFramebufferTexture2D), F(glTexParameteri), F(glClear),
	F(glClearStencil), F(glCullFace), F(glDepthFunc), F(glColorMask), F(glBindRenderbuffer),
	F(glRenderbufferStorage), F(glPolygonOffset), F(glClearDepthf), F(glClearColor), F(glDeleteFramebuffers),
	F(glDeleteRenderbuffers), F(glGetUniformLocation),
#undef F
};

void *gl_real_fn(const char *name) {
	for (size_t i = 0; i < sizeof(model_fns) / sizeof(model_fns[0]); i++)
		if (!strcmp(model_fns[i].name, name))
			return model_fns[i].fn;
	return NULL;
}

/* The wrapper of a function, with the model behind it. */
static void *wrap(uint32_t gli) {
	void **real = gl_wraps[gli].real;
	if (!*real) {
		*real = gl_real_fn(gl_wraps[gli].name);
		if (!*real) {
			fprintf(stderr, "gtsim: no model for %s\n", gl_wraps[gli].name);
			exit(2);
		}
	}
	return gl_wraps[gli].wrapper;
}
#define W(name) ((__typeof__(&name))wrap(GLI_##name))

/* ------------------------------------------------------------------ */
/* The replayer                                                        */
/* ------------------------------------------------------------------ */

static FILE *ans_file;
static uint8_t seen_prog[65536];
static uint32_t seen_buf[16384];
static int seen_buf_n;

static int buf_seen(uint32_t b) {
	for (int i = 0; i < seen_buf_n; i++)
		if (seen_buf[i] == b)
			return 1;
	if (seen_buf_n < 16384)
		seen_buf[seen_buf_n++] = b;
	return 0;
}

static uint32_t U(const char *s) { return (uint32_t)strtoll(s, NULL, 0); }
static float Fl(const char *s) { return strtof(s, NULL); }
static void *P(const char *s) {
	if (!strcmp(s, "(nil)"))
		return NULL;
	return (void *)(uintptr_t)(uint32_t)strtoull(s, NULL, 0);
}

static void answer(const char *what, const int32_t *v, int n) {
	fprintf(ans_file, "%s", what);
	for (int i = 0; i < n; i++)
		fprintf(ans_file, " %d", v[i]);
	fputc('\n', ans_file);
}

static void end_frame(void) {
	if (gt_on)
		gt_swap();
	else
		vglSwapBuffers(GL_FALSE);
	frame_no++;
	if (gt_cfg && !gt_on)
		gt_start();
}

/* One trace line; the number of calls made. */
static int replay_line(char *line) {
	char *open = strchr(line, '(');
	char *close = strrchr(line, ')');
	if (strncmp(line, "gl", 2) || !open || !close)
		return 0;
	*open = 0;
	*close = 0;
	const char *fn = line;
	char *a[16];
	int n = 0;
	for (char *t = strtok(open + 1, ","); t && n < 16; t = strtok(NULL, ",")) {
		while (*t == ' ')
			t++;
		a[n++] = t;
	}
	int reads = 0;      /* the call reads the game's memory */
#define IS(x) (!strcmp(fn, x))
	if (IS("glActiveTexture")) W(glActiveTexture)(U(a[0]));
	else if (IS("glBindTexture")) W(glBindTexture)(U(a[0]), U(a[1]));
	else if (IS("glBindBuffer")) {
		uint32_t target = U(a[0]), b = U(a[1]);
		W(glBindBuffer)(target, b);
		if (b && !buf_seen(b) && (target == GL_ARRAY_BUFFER || target == GL_ELEMENT_ARRAY_BUFFER)) {
			/* its data came before the capture: give it some */
			uint32_t size = target == GL_ELEMENT_ARRAY_BUFFER ? 0x10000 : 0x40000;
			W(glBufferData)(target, size, (const void *)(uintptr_t)(0x88000000u + (mix(b) & 0x3ffff0u)), GL_STATIC_DRAW);
			arena_bump();
		}
	}
	else if (IS("glDisable")) W(glDisable)(U(a[0]));
	else if (IS("glEnable")) W(glEnable)(U(a[0]));
	else if (IS("glUseProgram")) {
		uint32_t p = U(a[0]);
		if (p && p < 65536 && !seen_prog[p]) {
			seen_prog[p] = 1;
			W(glLinkProgram)(p);
		}
		W(glUseProgram)(p);
	}
	else if (IS("glStencilMask")) W(glStencilMask)(U(a[0]));
	else if (IS("glStencilOp")) W(glStencilOp)(U(a[0]), U(a[1]), U(a[2]));
	else if (IS("glStencilFunc")) W(glStencilFunc)(U(a[0]), U(a[1]), U(a[2]));
	else if (IS("glDepthMask")) W(glDepthMask)(U(a[0]));
	else if (IS("glViewport")) W(glViewport)(U(a[0]), U(a[1]), U(a[2]), U(a[3]));
	else if (IS("glScissor")) W(glScissor)(U(a[0]), U(a[1]), U(a[2]), U(a[3]));
	else if (IS("glBlendFunc")) W(glBlendFunc)(U(a[0]), U(a[1]));
	else if (IS("glBlendFuncSeparate")) W(glBlendFuncSeparate)(U(a[0]), U(a[1]), U(a[2]), U(a[3]));
	else if (IS("glEnableVertexAttribArray")) W(glEnableVertexAttribArray)(U(a[0]));
	else if (IS("glDisableVertexAttribArray")) W(glDisableVertexAttribArray)(U(a[0]));
	else if (IS("glFramebufferRenderbuffer")) W(glFramebufferRenderbuffer)(U(a[0]), U(a[1]), U(a[2]), U(a[3]));
	else if (IS("glBindFramebuffer")) W(glBindFramebuffer)(U(a[0]), U(a[1]));
	else if (IS("glFramebufferTexture2D")) W(glFramebufferTexture2D)(U(a[0]), U(a[1]), U(a[2]), U(a[3]), U(a[4]));
	else if (IS("glTexParameteri")) W(glTexParameteri)(U(a[0]), U(a[1]), U(a[2]));
	else if (IS("glPolygonOffset")) W(glPolygonOffset)(Fl(a[0]), Fl(a[1]));
	else if (IS("glClear")) W(glClear)(U(a[0]));
	else if (IS("glClearStencil")) W(glClearStencil)(U(a[0]));
	else if (IS("glCullFace")) W(glCullFace)(U(a[0]));
	else if (IS("glClearDepthf")) W(glClearDepthf)(Fl(a[0]));
	else if (IS("glClearColor")) W(glClearColor)(Fl(a[0]), Fl(a[1]), Fl(a[2]), Fl(a[3]));
	else if (IS("glColorMask")) W(glColorMask)(U(a[0]), U(a[1]), U(a[2]), U(a[3]));
	else if (IS("glDepthFunc")) W(glDepthFunc)(U(a[0]));
	else if (IS("glPixelStorei")) W(glPixelStorei)(U(a[0]), U(a[1]));
	else if (IS("glBindRenderbuffer")) W(glBindRenderbuffer)(U(a[0]), U(a[1]));
	else if (IS("glRenderbufferStorage")) W(glRenderbufferStorage)(U(a[0]), U(a[1]), U(a[2]), U(a[3]));
	else if (IS("glVertexAttribPointer")) W(glVertexAttribPointer)(U(a[0]), U(a[1]), U(a[2]), U(a[3]), U(a[4]), P(a[5]));
	else if (IS("glUniform1f")) W(glUniform1f)(U(a[0]), Fl(a[1]));
	else if (IS("glUniform4f")) W(glUniform4f)(U(a[0]), Fl(a[1]), Fl(a[2]), Fl(a[3]), Fl(a[4]));
	else if (IS("glUniform1i")) W(glUniform1i)(U(a[0]), U(a[1]));
	else if (IS("glUniform4fv")) { W(glUniform4fv)(U(a[0]), U(a[1]), P(a[2])); reads = 1; }
	else if (IS("glUniform1fv")) { W(glUniform1fv)(U(a[0]), U(a[1]), P(a[2])); reads = 1; }
	else if (IS("glUniform1iv")) { W(glUniform1iv)(U(a[0]), U(a[1]), P(a[2])); reads = 1; }
	else if (IS("glUniformMatrix4fv")) { W(glUniformMatrix4fv)(U(a[0]), U(a[1]), U(a[2]), P(a[3])); reads = 1; }
	else if (IS("glDrawElements")) { W(glDrawElements)(U(a[0]), U(a[1]), U(a[2]), P(a[3])); reads = 1; }
	else if (IS("glDrawArrays")) { W(glDrawArrays)(U(a[0]), U(a[1]), U(a[2])); reads = 1; }
	else if (IS("glBufferData")) { W(glBufferData)(U(a[0]), U(a[1]), P(a[2]), U(a[3])); reads = 1; }
	else if (IS("glBufferSubData")) { W(glBufferSubData)(U(a[0]), U(a[1]), U(a[2]), P(a[3])); reads = 1; }
	else if (IS("glTexImage2D")) {
		W(glTexImage2D)(U(a[0]), U(a[1]), U(a[2]), U(a[3]), U(a[4]), U(a[5]), U(a[6]), U(a[7]), P(a[8]));
		reads = 1;
	}
	else if (IS("glTexSubImage2D")) {
		W(glTexSubImage2D)(U(a[0]), U(a[1]), U(a[2]), U(a[3]), U(a[4]), U(a[5]), U(a[6]), U(a[7]), P(a[8]));
		reads = 1;
	}
	else if (IS("glDeleteTextures") || IS("glDeleteBuffers") || IS("glDeleteFramebuffers") || IS("glDeleteRenderbuffers")) {
		/* the names are in the game's memory, which the trace does not have: use made-up ones */
		GLuint ids[4];
		int cnt = (int)U(a[0]);
		if (cnt > 4)
			cnt = 4;
		for (int i = 0; i < cnt; i++)
			ids[i] = 200 + (mix(U(a[1]) + i) & 63);
		if (IS("glDeleteTextures")) W(glDeleteTextures)(cnt, ids);
		else if (IS("glDeleteBuffers")) W(glDeleteBuffers)(cnt, ids);
		else if (IS("glDeleteFramebuffers")) W(glDeleteFramebuffers)(cnt, ids);
		else W(glDeleteRenderbuffers)(cnt, ids);
	}
	else if (IS("glGenTextures") || IS("glGenBuffers") || IS("glGenFramebuffers") || IS("glGenRenderbuffers")) {
		GLuint ids[8];
		int cnt = (int)U(a[0]);
		if (cnt > 8)
			cnt = 8;
		if (IS("glGenTextures")) W(glGenTextures)(cnt, ids);
		else if (IS("glGenBuffers")) W(glGenBuffers)(cnt, ids);
		else if (IS("glGenFramebuffers")) W(glGenFramebuffers)(cnt, ids);
		else W(glGenRenderbuffers)(cnt, ids);
		answer(fn, (int32_t *)ids, cnt);
	}
	else if (IS("glGetUniformLocation")) {
		char name[128];
		snprintf(name, sizeof(name), "%s", a[1]);
		GLint r = W(glGetUniformLocation)(U(a[0]), name);
		answer(fn, &r, 1);
	}
	else if (IS("glGetIntegerv")) {
		int32_t v[4] = { -7, -7, -7, -7 };
		W(glGetIntegerv)(U(a[0]), v);
		char what[64];
		snprintf(what, sizeof(what), "glGetIntegerv %s", a[0]);
		answer(what, v, 4);
	}
	else if (IS("glGetFloatv")) {
		float f[4] = { -7, -7, -7, -7 };
		W(glGetFloatv)(U(a[0]), f);
		int32_t v[4];
		for (int i = 0; i < 4; i++)
			v[i] = (int32_t)(f[i] * 16);
		char what[64];
		snprintf(what, sizeof(what), "glGetFloatv %s", a[0]);
		answer(what, v, 4);
	}
	else if (IS("glIsEnabled")) {
		int32_t v = W(glIsEnabled)(U(a[0]));
		char what[64];
		snprintf(what, sizeof(what), "glIsEnabled %s", a[0]);
		answer(what, &v, 1);
	}
	else if (IS("glGetVertexAttribiv")) {
		int32_t v = -7;
		W(glGetVertexAttribiv)(U(a[0]), U(a[1]), &v);
		char what[64];
		snprintf(what, sizeof(what), "glGetVertexAttribiv %s %s", a[0], a[1]);
		answer(what, &v, 1);
	}
	else if (IS("glGetVertexAttribPointerv")) {
		void *p = (void *)1;
		W(glGetVertexAttribPointerv)(U(a[0]), U(a[1]), &p);
		int32_t v = (int32_t)(uintptr_t)p;
		char what[64];
		snprintf(what, sizeof(what), "glGetVertexAttribPointerv %s", a[0]);
		answer(what, &v, 1);
	}
	else {
		if (opt_verbose)
			fprintf(stderr, "gtsim: %s skipped\n", fn);
		return 0;
	}
#undef IS
	if (reads)
		arena_bump();
	return 1;
}

/* ------------------------------------------------------------------ */
/* D3DThread (loader/d3dq.c): gtsim d3d [-j]                           */
/* ------------------------------------------------------------------ */

/* d3dq.c's host hooks and what the rest of the loader gives it */
int d3dq_test_add(const char *name, void *fn);
void d3dq_test_enable(void);
void *d3dq_test_uitask(void *orig, void *run);
int d3dq_test_trivial(uintptr_t a);
uint64_t d3dq_dispatch(uint32_t idx, uint32_t *args);
void d3dq_gl_frame(void);
void d3dq_frame(void);
void d3dq_report(void);
static uint32_t frames_presented;
void *je_malloc(size_t n) { return malloc(n); }
void je_free(void *p) {
	/* poisoned: memory freed too early shows in the checksums */
	if (p)
		memset(p, 0xdd, malloc_usable_size(p));
	free(p);
}
void vbgpu_set_gl_thread(int tid) { (void)tid; }
int guicache_every(void) { return 1; }
uint32_t prof_frame_count(void) { return frame_no; }
void sdl_d3d_presented(void) { frame_no++; frames_presented++; }
int so_redirect(void *m, void *fn, void *ctx) { (void)m; (void)fn; (void)ctx; return 0; }
void *so_find_by_addr_u(uintptr_t a) { (void)a; return NULL; }
void *so_symbol(void *m, const char *n) { (void)m; (void)n; return NULL; }
void *so_symbol_any(const char *n) { (void)n; return NULL; }
int so_patch_import(void *m, const char *n, void *fn) { (void)m; (void)n; (void)fn; return 0; }

/* The fake layer: runs on the GL thread only. */
typedef struct {
	uint32_t vp[6];
	uint8_t *vb[4];
	uint32_t off[4], stride[4];
	uint32_t draws;
} fdev_t;
static fdev_t fdev;
#define LOG_MAX (1u << 20)
static uint32_t gl_log[LOG_MAX], want_log[LOG_MAX];
static uint32_t gl_n, want_n;
static volatile uint32_t wrong_thread, rpc_wrong, vp_wrong;

static uint32_t crc(const void *v, uint32_t n) {
	const uint8_t *p = v;
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 16777619u;
	return h;
}
static void on_gl(void) {
	if (gt_tp() != gt_gl_tp)
		wrong_thread++;
}
static void fjitter(void) {
	if (opt_jitter && (rand() & 7) == 0)
		usleep(rand() % 400);
}
#define BUF_DATA_P(o) (*(uint8_t **)((uint8_t *)(o) + 0x38))
static int f_lock(uint8_t *o, uint32_t off, uint32_t size, void **pp, uint32_t flags) {
	(void)size; (void)flags;
	on_gl();
	fjitter();
	*pp = BUF_DATA_P(o) + off;
	(*(uint32_t *)(o + 0x50))++;
	return 0;
}
static int f_unlock(uint8_t *o) {
	on_gl();
	(*(uint32_t *)(o + 0x50))--;
	return 0;
}
static int f_lock_t44(uint8_t *i, uint32_t off, uint32_t size, void **pp, uint32_t flags) {
	return f_lock(i - 44, off, size, pp, flags);
}
static int f_unlock_t44(uint8_t *i) { return f_unlock(i - 44); }
static int f_set_stream(fdev_t *d, uint32_t s, uint8_t *vb9, uint32_t off, uint32_t stride) {
	on_gl();
	d->vb[s] = vb9 ? vb9 - 44 : NULL;
	d->off[s] = off;
	d->stride[s] = stride;
	return 0;
}
static int f_draw(fdev_t *d, uint32_t type, uint32_t start, uint32_t prims) {
	(void)type;
	on_gl();
	fjitter();
	const uint8_t *p = BUF_DATA_P(d->vb[0]) + d->off[0] + start * d->stride[0];
	gl_log[gl_n++] = crc(p, prims * 3 * d->stride[0]);
	W(glEnable)(GL_DEPTH_TEST);
	W(glDepthMask)(GL_TRUE);
	d->draws++;
	return 0;
}
static int f_vsc(fdev_t *d, uint32_t start, const float *data, uint32_t count) {
	(void)d;
	on_gl();
	gl_log[gl_n++] = crc(data, count * 16) ^ start;
	return 0;
}
static int f_dipup(fdev_t *d, uint32_t type, uint32_t minvi, uint32_t numv, uint32_t prims, const void *idx,
                   uint32_t fmt, const void *verts, uint32_t stride) {
	(void)d; (void)type;
	on_gl();
	fjitter();
	gl_log[gl_n++] = crc(idx, prims * 3 * (fmt == 102 ? 4 : 2)) ^ crc((const uint8_t *)verts, (minvi + numv) * stride);
	d->draws++;
	return 0;
}
static int f_setvp(fdev_t *d, const uint32_t *vp) {
	on_gl();
	memcpy(d->vp, vp, 24);
	return 0;
}
static int f_getvp(fdev_t *d, uint32_t *vp) {
	on_gl();
	memcpy(vp, d->vp, 24);
	return 0;
}
/* like Aspyr's: render target 0 set to another surface resets the viewport */
static void *f_rt;
static int f_setrt(fdev_t *d, uint32_t i, void *surf) {
	on_gl();
	if (i != 0 || surf == NULL || surf == f_rt)
		return 0;
	f_rt = surf;
	uint32_t vp[6] = { 0, 0, 640 + ((uintptr_t)surf & 0xff), 480, 0, 0x3f800000 };
	memcpy(d->vp, vp, 24);
	return 0;
}
static int f_count(fdev_t *d, uint32_t *out) {
	on_gl();
	*out = d->draws;
	return 0;
}
static int f_present(fdev_t *d) {
	(void)d;
	on_gl();
	fjitter();
	W(glDisable)(GL_DEPTH_TEST);
	vglSwapBuffers(GL_FALSE);
	d3dq_gl_frame();
	gt_d3d_swapped();
	return 0;
}

/* render states like Aspyr's: SetRenderState stores the value (or records
 * it while a state block is recorded), GetRenderState reads it back */
static uint32_t f_rs[256], f_rec, f_sb[256], f_sb_set[256];
static int f_setrs(fdev_t *d, uint32_t s, uint32_t v) {
	(void)d;
	on_gl();
	fjitter();
	if (f_rec) {
		f_sb[s & 255] = v;
		f_sb_set[s & 255] = 1;
	} else {
		f_rs[s & 255] = v;
	}
	return 0;
}
static int f_getrs(fdev_t *d, uint32_t s, uint32_t *out) {
	(void)d;
	on_gl();
	*out = f_rs[s & 255];
	return 0;
}
static int f_sbbegin(fdev_t *d) {
	(void)d;
	on_gl();
	f_rec = 1;
	memset(f_sb_set, 0, sizeof(f_sb_set));
	return 0;
}
static int f_sbend(fdev_t *d, void **out) {
	(void)d;
	on_gl();
	f_rec = 0;
	*out = (void *)0x5b0;
	return 0;
}
static int f_sbapply(void *sb) {
	(void)sb;
	on_gl();
	for (int i = 0; i < 256; i++)
		if (f_sb_set[i])
			f_rs[i] = f_sb[i];
	return 0;
}
/* a queued call that changes a render state on its own, as a layer could:
 * the checks must catch it */
static int f_clear(fdev_t *d, uint32_t n, const void *rects, uint32_t flags, uint32_t color, uint32_t z, uint32_t st) {
	(void)d; (void)n; (void)rects; (void)z; (void)st;
	on_gl();
	if (flags & 0x80000000u)
		f_rs[150] = color;
	return 0;
}
/* GetDeclaration reads what never changes: it runs where it is called */
static volatile uint32_t direct_wrong;
static const uint32_t f_decl[6] = { 0x10000, 0x20000003, 0xc0000, 0x50002, 0xff, 0x11 };
static int f_getdecl(void *decl, uint32_t *elems, uint32_t *n) {
	(void)decl;
	if (gt_tp() != gt_game_tp)
		direct_wrong++;
	if (elems)
		memcpy(elems, f_decl, sizeof(f_decl));
	if (n)
		*n = 3;
	return 0;
}
/* the gamma ramp, like Aspyr's: on any thread but the UI thread it is a UI
 * task the layer waits for (here: the hook runs it on the GL thread) */
static volatile uint32_t ui_orig_on_gl, ui_orig_calls, ui_runs, ui_wrong;
static void (*ui_hook)(void *, void *);
static void f_uitask_orig(void *self, void *task) {
	(void)self;
	if (gt_tp() == gt_gl_tp)
		ui_orig_on_gl++;    /* the real one would wait for the game thread forever */
	ui_orig_calls++;
	*(int *)task += 100;
}
static void f_task_run(void *task) {
	(*(int *)task)++;
	ui_runs++;
}
static int f_gamma(fdev_t *d, uint32_t sw, uint32_t flags, const void *ramp) {
	(void)d; (void)sw; (void)flags; (void)ramp;
	on_gl();
	int t = 0;
	ui_hook(NULL, &t);
	if (t != 1)
		ui_wrong++;
	return 0;
}

static uint64_t call(int idx, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5,
                     uint32_t a6, uint32_t a7, uint32_t a8) {
	uint32_t a[12] = { a0, a1, a2, a3, a4, a5, a6, a7, a8, 0, 0, 0 };
	return d3dq_dispatch((uint32_t)idx, a);
}
#define P_(x) ((uint32_t)(uintptr_t)(x))

static uint8_t *make_buf(uint32_t size, uint32_t usage, uint32_t glbuf) {
	uint8_t *o = calloc(1, 0x80);
	*(uint32_t *)(o + 0x14) = usage;
	*(uint32_t *)(o + 0x30) = size;
	*(uint32_t *)(o + 0x34) = glbuf;       /* an index buffer's GL buffer */
	BUF_DATA_P(o) = malloc(size);
	memset(BUF_DATA_P(o), 0, size);
	return o;
}
static void fill(uint8_t *p, uint32_t n, uint32_t seed) {
	for (uint32_t i = 0; i < n; i++) {
		seed = seed * 1103515245u + 12345u;
		p[i] = (uint8_t)(seed >> 16);
	}
}

static int d3d_test(void) {
	d3dq_test_enable();
	int i_stream = d3dq_test_add("_ZN19IDirect3DDevice_Mac15SetStreamSourceEjP22IDirect3DVertexBuffer9jj", f_set_stream);
	int i_draw = d3dq_test_add("_ZN19IDirect3DDevice_Mac13DrawPrimitiveE17_D3DPRIMITIVETYPEjj", f_draw);
	int i_vsc = d3dq_test_add("_ZN19IDirect3DDevice_Mac24SetVertexShaderConstantFEjPKfj", f_vsc);
	int i_dipup = d3dq_test_add("_ZN19IDirect3DDevice_Mac22DrawIndexedPrimitiveUPE17_D3DPRIMITIVETYPEjjjPKv10_D3DFORMATS2_j",
	                            f_dipup);
	int i_setvp = d3dq_test_add("_ZN19IDirect3DDevice_Mac11SetViewportEPK13_D3DVIEWPORT9", f_setvp);
	int i_getvp = d3dq_test_add("_ZN19IDirect3DDevice_Mac11GetViewportEP13_D3DVIEWPORT9", f_getvp);
	int i_setrt = d3dq_test_add("_ZN19IDirect3DDevice_Mac15SetRenderTargetEmP17IDirect3DSurface9", f_setrt);
	int i_count = d3dq_test_add("_ZN19IDirect3DDevice_Mac17GetSomethingCountEPj", f_count);
	int i_present = d3dq_test_add("_ZN19IDirect3DDevice_Mac7PresentEPK7tagRECTS2_P6HWND__PK8_RGNDATA", f_present);
	int i_vlock = d3dq_test_add("_ZN25IDirect3DVertexBuffer_Mac4LockEjjPPvm", f_lock);
	int i_vunlock = d3dq_test_add("_ZN25IDirect3DVertexBuffer_Mac6UnlockEv", f_unlock);
	int i_ilock = d3dq_test_add("_ZThn44_N24IDirect3DIndexBuffer_Mac4LockEjjPPvm", f_lock_t44);
	int i_iunlock = d3dq_test_add("_ZThn44_N24IDirect3DIndexBuffer_Mac6UnlockEv", f_unlock_t44);
	int i_setrs = d3dq_test_add("_ZN19IDirect3DDevice_Mac14SetRenderStateE19_D3DRENDERSTATETYPEm", f_setrs);
	int i_getrs = d3dq_test_add("_ZN19IDirect3DDevice_Mac14GetRenderStateE19_D3DRENDERSTATETYPEPm", f_getrs);
	int i_sbbegin = d3dq_test_add("_ZN19IDirect3DDevice_Mac15BeginStateBlockEv", f_sbbegin);
	int i_sbend = d3dq_test_add("_ZN19IDirect3DDevice_Mac13EndStateBlockEPP20IDirect3DStateBlock9", f_sbend);
	int i_sbapply = d3dq_test_add("_ZN23IDirect3DStateBlock_Mac5ApplyEv", f_sbapply);
	int i_clear = d3dq_test_add("_ZN19IDirect3DDevice_Mac5ClearEmPK8_D3DRECTmmfm", f_clear);
	int i_getdecl = d3dq_test_add("_ZN30IDirect3DVertexDeclaration_Mac14GetDeclarationEP18_D3DVERTEXELEMENT9Pj",
	                              f_getdecl);
	int i_gamma = d3dq_test_add("_ZN19IDirect3DDevice_Mac12SetGammaRampEjmPK13_D3DGAMMARAMP", f_gamma);
	ui_hook = (void (*)(void *, void *))d3dq_test_uitask((void *)f_uitask_orig, (void *)f_task_run);
	/* the detector of functions that only return a constant or a field */
	{
		static const uint16_t yes[][3] = { { 0x4770, 0, 0 }, { 0x2000, 0x4770, 0 }, { 0x2001, 0x4770, 0 },
		                                   { 0x6a40, 0x4770, 0 }, { 0x6b80, 0x4770, 0 }, { 0xf8d0, 0x0640, 0x4770 } };
		static const uint16_t no[][3] = { { 0x2100, 0x4770, 0 }, { 0x2000, 0x4771, 0 }, { 0x6a41, 0x4770, 0 },
		                                  { 0x6a48, 0x4770, 0 }, { 0xf8d0, 0x1640, 0x4770 }, { 0xf8d1, 0x0640, 0x4770 },
		                                  { 0xe92d, 0x4830, 0x4605 }, { 0xeb00, 0x0081, 0xf242 } };
		uint32_t bad_trivial = 0;
		for (unsigned k = 0; k < sizeof(yes) / sizeof(yes[0]); k++)
			bad_trivial += !d3dq_test_trivial((uintptr_t)yes[k] | 1) + d3dq_test_trivial((uintptr_t)yes[k]);
		for (unsigned k = 0; k < sizeof(no) / sizeof(no[0]); k++)
			bad_trivial += d3dq_test_trivial((uintptr_t)no[k] | 1);
		if (bad_trivial) {
			fprintf(stderr, "d3d test: the trivial function detector was wrong %u times\n", bad_trivial);
			return 6;
		}
	}
	uint32_t model_rs[256] = { 0 }, rs_wrong = 0, rs_wrong_other = 0, rs_gets = 0, gammas = 0, sb_open = 0;
	uint32_t rec_set[256] = { 0 }, rec_val[256] = { 0 };

	/* the GL thread starts at the end of the first frame, the queue on the next */
	end_frame();
	while (gt_gl_tp == 0)
		usleep(100);
	d3dq_frame();
	if (!gt_d3d) {
		fprintf(stderr, "d3d test: the queue did not turn on\n");
		return 1;
	}
	uint8_t *vb1 = make_buf(4096, 0x200, 0), *vb2 = make_buf(8192, 0x200, 0), *vb3 = make_buf(2048, 0x200, 0);
	uint8_t *ib = make_buf(1024, 0x200, 0);
	uint8_t *verts = malloc(4096);
	uint32_t draws_issued = 0;
	uint32_t vp[6] = { 0, 0, 960, 544, 0, 0x3f800000 };
	for (uint32_t f = 0; f < 400; f++) {
		vp[2] = 900 + f % 60;
		call(i_setvp, P_(&fdev), P_(vp), 0, 0, 0, 0, 0, 0, 0);
		uint32_t got[6];
		call(i_getvp, P_(&fdev), P_(got), 0, 0, 0, 0, 0, 0, 0);
		if (memcmp(got, vp, 24))
			vp_wrong++;
		/* DISCARD: new contents every draw */
		for (uint32_t b = 0; b < 8; b++) {
			uint8_t *p = NULL;
			call(i_vlock, P_(vb1 + 44) - 44, 0, 0, P_(&p), 0x2000, 0, 0, 0, 0);
			fill(p, 4096, f * 131 + b);
			call(i_vunlock, P_(vb1), 0, 0, 0, 0, 0, 0, 0, 0);
			call(i_stream, P_(&fdev), 0, P_(vb1 + 44), 0, 16, 0, 0, 0, 0);
			call(i_draw, P_(&fdev), 4, 0, 64, 0, 0, 0, 0, 0);
			want_log[want_n++] = crc(p, 64 * 3 * 16);
			draws_issued++;
		}
		/* NOOVERWRITE: a new region each time, DISCARD at the start of a frame */
		for (uint32_t b = 0; b < 8; b++) {
			uint8_t *p = NULL;
			call(i_vlock, P_(vb2), b * 1024, 1024, P_(&p), b == 0 ? 0x2000 : 0x1000, 0, 0, 0, 0);
			fill(p, 1024, f * 977 + b * 7);
			call(i_vunlock, P_(vb2), 0, 0, 0, 0, 0, 0, 0, 0);
			call(i_stream, P_(&fdev), 0, P_(vb2 + 44), b * 1024, 16, 0, 0, 0, 0);
			call(i_draw, P_(&fdev), 4, 0, 21, 0, 0, 0, 0, 0);
			want_log[want_n++] = crc(p, 21 * 3 * 16);
			draws_issued++;
		}
		/* a plain lock of part of a small buffer: the rest keeps its contents */
		{
			uint8_t *p = NULL;
			uint32_t off = (f % 4) * 256;
			call(i_vlock, P_(vb3), off, 256, P_(&p), 0, 0, 0, 0, 0);
			fill(p, 256, f * 31);
			call(i_vunlock, P_(vb3), 0, 0, 0, 0, 0, 0, 0, 0);
			call(i_stream, P_(&fdev), 0, P_(vb3 + 44), 0, 16, 0, 0, 0, 0);
			call(i_draw, P_(&fdev), 4, 0, 42, 0, 0, 0, 0, 0);
			want_log[want_n++] = crc(p - off, 42 * 3 * 16);
			draws_issued++;
		}
		/* shader constants */
		float c[16];
		for (int k = 0; k < 16; k++)
			c[k] = (float)(f * 16 + k);
		call(i_vsc, P_(&fdev), 8, P_(c), 4, 0, 0, 0, 0, 0);
		want_log[want_n++] = crc(c, 64) ^ 8;
		/* an index buffer in plain memory filled for a UP draw */
		for (uint32_t b = 0; b < 2; b++) {
			uint16_t *ix = NULL;
			call(i_ilock, P_(ib + 44), 0, 0, P_(&ix), b ? 0 : 0x2000, 0, 0, 0, 0);
			for (int k = 0; k < 90; k++)
				ix[k] = (uint16_t)((k * 7 + f + b) % 100);
			call(i_iunlock, P_(ib + 44), 0, 0, 0, 0, 0, 0, 0, 0);
			fill(verts, 100 * 20, f * 3 + b);
			call(i_dipup, P_(&fdev), 4, 0, 100, 30, P_(ix), 101, P_(verts), 20);
			want_log[want_n++] = crc(ix, 180) ^ crc(verts, 2000);
			fill(verts, 4096, 99);   /* the game reuses its memory at once */
			draws_issued++;
		}
		/* a call the game waits for sees everything before it done */
		if (f % 10 == 0) {
			uint32_t n = 0;
			call(i_count, P_(&fdev), P_(&n), 0, 0, 0, 0, 0, 0, 0);
			if (n != draws_issued)
				rpc_wrong++;
		}
		/* a render target change: GetViewport asks the layer */
		if (f % 25 == 0) {
			/* the same surface twice keeps the viewport, another one resets it */
			uint32_t surf = (f / 50) & 1 ? 0x1200 : 0x3400;
			call(i_setrt, P_(&fdev), 0, surf, 0, 0, 0, 0, 0, 0);
			call(i_getvp, P_(&fdev), P_(got), 0, 0, 0, 0, 0, 0, 0);
			int changed = f % 50 == 0;
			if (changed ? got[2] != 640 + (surf & 0xff) || got[3] != 480 : memcmp(got, vp, 24) != 0)
				vp_wrong++;
		}
		if (f % 3 == 0) {
			GLint v[4];
			W(glEnable)(GL_BLEND);
			W(glGetIntegerv)(GL_VIEWPORT, v);
			W(glDisable)(GL_BLEND);
		}
		/* render states: the game sets some and reads some back */
		for (uint32_t k = 0; k < 10; k++) {
			uint32_t s = (f * 7 + k * 13) % 230 + 1;
			uint32_t v = f * 1000 + k;
			call(i_setrs, P_(&fdev), s, v, 0, 0, 0, 0, 0, 0);
			if (sb_open) {
				rec_set[s] = 1;
				rec_val[s] = v;
			} else {
				model_rs[s] = v;
			}
		}
		/* a state block recorded over a few frames, applied later */
		if (f % 40 == 5) {
			call(i_sbbegin, P_(&fdev), 0, 0, 0, 0, 0, 0, 0, 0);
			memset(rec_set, 0, sizeof(rec_set));
			sb_open = 1;
		}
		if (f % 40 == 7) {
			void *sb = NULL;
			call(i_sbend, P_(&fdev), P_(&sb), 0, 0, 0, 0, 0, 0, 0);
			sb_open = 0;
		}
		if (f % 40 == 20) {
			call(i_sbapply, 0x5b0, 0, 0, 0, 0, 0, 0, 0, 0);
			for (int s = 0; s < 256; s++)
				if (rec_set[s])
					model_rs[s] = rec_val[s];
		}
		/* from frame 100 on, Clear changes state 150 behind the game's back */
		if (f >= 100 && f % 20 == 0) {
			call(i_clear, P_(&fdev), 0, 0, 0x80000001u, 0x150000 + f, 0, 0, 0, 0);
			model_rs[150] = 0x150000 + f;
		}
		for (uint32_t k = 0; k < 12; k++) {
			uint32_t s = k == 11 ? 150 : (f * 11 + k * 17) % 256;
			uint32_t got = 0xdeadbeef;
			call(i_getrs, P_(&fdev), s, P_(&got), 0, 0, 0, 0, 0, 0);
			rs_gets++;
			if (got != model_rs[s]) {
				if (s == 150)
					rs_wrong++;
				else if (rs_wrong_other++ < 5)
					fprintf(stderr, "d3d test: frame %u: GetRenderState(%u) gave 0x%x, want 0x%x\n", f, s, got,
					        model_rs[s]);
			}
		}
		/* GetDeclaration, right here */
		{
			uint32_t el[6] = { 0 }, n = 0;
			call(i_getdecl, 0x7700, P_(el), P_(&n), 0, 0, 0, 0, 0, 0);
			if (n != 3 || memcmp(el, f_decl, sizeof(el)))
				direct_wrong++;
		}
		/* the gamma ramp: a UI task on the GL thread runs there, on the game
		 * thread it goes the usual way */
		if (f % 30 == 3) {
			call(i_gamma, P_(&fdev), 0, 1, 0x1000, 0, 0, 0, 0, 0);
			gammas++;
			int t = 0;
			ui_hook(NULL, &t);
			if (t != 100)
				ui_wrong++;
		}
		call(i_present, P_(&fdev), 0, 0, 0, 0, 0, 0, 0, 0);
		if (f % 100 == 99)
			d3dq_report();
	}
	uint32_t n = 0;
	call(i_count, P_(&fdev), P_(&n), 0, 0, 0, 0, 0, 0, 0);    /* everything has run */
	uint32_t bad = 0;
	if (gl_n != want_n)
		bad++;
	for (uint32_t k = 0; k < want_n && k < gl_n; k++)
		if (gl_log[k] != want_log[k] && bad++ < 5)
			fprintf(stderr, "d3d test: check %u: layer saw %08x, game wrote %08x\n", k, gl_log[k], want_log[k]);
	fprintf(stderr, "d3d test%s: %u frames, %u checks (%u seen), %u wrong, %u calls on the wrong thread, %u waits "
	        "that saw too little, %u viewports wrong, %u lock mismatches, %u model calls (%u at once from two threads)\n",
	        opt_jitter ? " with pauses" : "", frames_presented, want_n, gl_n, bad, wrong_thread, rpc_wrong, vp_wrong,
	        d3d_lock_wrong, calls_total, concurrent_gl);
	fprintf(stderr, "d3d test%s: %u render state reads, %u wrong (all of state 150 before its check caught the "
	        "change behind the copy; %u caught), %u wrong elsewhere | GetDeclaration: %u wrong | UI tasks: %u of %u "
	        "run on the GL thread, %u wrong, the original %u times on the GL thread\n",
	        opt_jitter ? " with pauses" : "", rs_gets, rs_wrong, d3d_rs_flagged, rs_wrong_other, direct_wrong, ui_runs,
	        gammas, ui_wrong, ui_orig_on_gl);
	int rs_bad = rs_wrong_other || rs_wrong > 3 || d3d_rs_flagged != 1;
	int ui_bad = ui_runs != gammas || ui_wrong || ui_orig_on_gl || ui_orig_calls != gammas;
	return bad || wrong_thread || rpc_wrong || vp_wrong || d3d_lock_wrong || concurrent_gl || rs_bad || direct_wrong ||
	       ui_bad ? 5 : 0;
}

int main(int argc, char **argv) {
	if (argc >= 2 && !strcmp(argv[1], "d3d")) {
		opt_threaded = 1;
		opt_jitter = argc > 2 && !strcmp(argv[2], "-j");
		ev_file = fopen("/dev/null", "w");
		ans_file = fopen("/dev/null", "w");
		arena_init();
		model_init();
		gt_init();
		return d3d_test();
	}
	if (argc < 4) {
		fprintf(stderr, "usage: gtsim 0|1 events.txt answers.txt [-j] trace.txt...\n");
		return 1;
	}
	opt_threaded = atoi(argv[1]);
	ev_file = fopen(argv[2], "w");
	ans_file = fopen(argv[3], "w");
	int first = 4;
	if (argc > 4 && !strcmp(argv[4], "-j")) {
		opt_jitter = 1;
		first = 5;
	}
	arena_init();
	model_init();
	gt_init();
	char line[4096];
	uint32_t calls = 0, frames = 0;
	for (int f = first; f < argc; f++) {
		FILE *in = fopen(argv[f], "r");
		if (!in) {
			perror(argv[f]);
			return 1;
		}
		while (fgets(line, sizeof(line), in)) {
			line[strcspn(line, "\r\n")] = 0;
			if (!strncmp(line, "==== end of frame", 17)) {
				end_frame();
				frames++;
				continue;
			}
			calls += replay_line(line);
		}
		fclose(in);
	}
	gt_sync_loader("end");
	fflush(ev_file);
	fflush(ans_file);
	char report[2048];
	report[0] = 0;
	gt_report(report, sizeof(report));
	fprintf(stderr, "gtsim mode %d: %u frames, %u calls replayed, %u model calls; concurrent model calls %u, "
	        "GL thread touched game memory %u, wrong index ranges %u, state copy wrong %u\n%s\n",
	        opt_threaded, frames, calls, calls_total, concurrent_gl, gl_thread_touches, hint_bad, copy_wrong, report);
	return concurrent_gl || gl_thread_touches || hint_bad || copy_wrong ? 4 : 0;
}
