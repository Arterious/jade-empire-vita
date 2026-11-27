#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>

#include <vitaGL.h>

#include "config.h"
#include "gl_glue.h"
#include "glthread.h"
#include "guicache.h"
#include "gl_internal.h"
#include "heap.h"
#include "log.h"
#include "plat.h"
#include "prof.h"
#include "so_util.h"
#include "shaderwarm.h"
#include "vbgpu.h"
#include "usercfg.h"
#include "vitagl_je.h"

/* The newlib heap size the loader asks for (main.c). */
extern uint32_t _newlib_heap_size_user;

#define JE_GL_DEPTH_COMPONENT32F    0x8CAC
#define JE_GL_DEPTH32F_STENCIL8     0x8CAD
#define JE_GL_SAMPLE_BUFFERS        0x80A8
#define JE_GL_SAMPLES               0x80A9
#define JE_GL_DRAW_BUFFER           0x0C01
#define JE_GL_MULTISAMPLE           0x809D
#define JE_GL_DITHER                0x0BD0
#define JE_GL_DEPTH_STENCIL         0x84F9
#define JE_GL_HIGH_FLOAT            0x8DF2
#define JE_GL_ALREADY_SIGNALED      0x911A
#define JE_GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define JE_GL_RENDERBUFFER_WIDTH    0x8D42
#define JE_GL_RENDERBUFFER_HEIGHT   0x8D43
#define JE_GL_RENDERBUFFER_INTERNAL_FORMAT 0x8D44
#define JE_GL_RENDERBUFFER_RED_SIZE 0x8D50   /* ... GREEN, BLUE, ALPHA_SIZE */
#define JE_GL_RENDERBUFFER_ALPHA_SIZE 0x8D53
#define JE_GL_TEXTURE_BORDER_COLOR  0x1004
#define JE_GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#define JE_GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define JE_GL_UNSIGNED_SHORT_5_6_5  0x8363
#define JE_GL_STENCIL_INDEX1        0x8D46
#define JE_GL_STENCIL_INDEX4        0x8D47
#define JE_GL_STENCIL_INDEX16       0x8D49

#define GLTRACE_PATH   DATA_PATH "/gltrace.txt"
#define SHADERS_PATH   DATA_PATH "/shaders.txt"

/* Shader and program names are small; the per-name tables cover 0..4095. */
#define MAX_NAMES      0x1000

/* Repeated log lines: the first `first` times, then once every 1024. */
static int often(unsigned *count, int first)
{
	unsigned n = (*count)++;
	return (int)n < first || (n & 0x3ff) == 0;
}

/* Uniform locations hash with Fibonacci hashing. */
static inline uint32_t loc_hash(GLint loc)
{
	return (uint32_t)loc * 0x9e3779b1u;
}

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

#define VSC_SLOTS 0x1000
typedef struct {
	GLint loc;                 /* 0: free */
	GLuint prog;
	const vsc_map_t *map;      /* the program's compaction map */
	float (*cache)[4];         /* the constants last sent, map->count of them */
	int dirty;                 /* something else wrote the location: send again */
} vsc_entry_t;
static vsc_entry_t s_vsc[VSC_SLOTS];
static int s_vsc_count;

/* The constant cache (ConstantCache in settings.ini): the last values sent
 * to each glUniform4fv location, so that repeats can be dropped. */
#define CC_SLOTS 0x800
#define CC_MAX   0x600         /* then the cache starts over */
typedef struct {
	GLint loc;                 /* 0: free */
	GLsizei count;             /* vec4s in values; 0 forces the next upload */
	void *values;
} cc_entry_t;
static cc_entry_t s_cc[CC_SLOTS];
static int s_cc_count;
static int s_constant_cache = -1;     /* -1 until read from settings.ini */
static int s_compact_constants = -1;  /* likewise CompactConstants */

/* Every uniform location vitaGL handed out, to drop uploads to locations
 * it never gave (vitaGL would write through them). */
#define ULOC_SLOTS 0x2000
#define ULOC_MAX   0x1800
static GLint s_uloc[ULOC_SLOTS];
static int s_uloc_count;
static int s_uloc_off;        /* table full: every location is let through */

/* Per shader and per program. */
static uint8_t s_shader_is_vs[MAX_NAMES];
static char *s_shader_src[MAX_NAMES];          /* the source given to vitaGL */
static vsc_map_t *s_shader_map[MAX_NAMES];    /* compacted vertex shaders */
static uint16_t s_prog_vs[MAX_NAMES], s_prog_fs[MAX_NAMES];
static const vsc_map_t *s_prog_map[MAX_NAMES];
static uint8_t s_prog_dumped[MAX_NAMES];       /* written to shaders.txt */
/* The "jeDebug" uniform of a program, reset to 0 at the next draw when
 * marked (nothing marks it in this version). */
static GLint s_prog_debug_loc[MAX_NAMES];
static uint8_t s_prog_debug_reset[MAX_NAMES];
static GLuint s_cur_prog;
static int s_glsl_rewritten;                  /* shaders glsl_translate changed */

/* Samplers: vitaGL's ps_texture_sN samplers are tied to texture stage N;
 * the game may try to point them elsewhere. */
#define MAX_SAMPLERS 0x1000
typedef struct {
	GLint loc;
	GLint unit;
} sampler_t;
static sampler_t s_samplers[MAX_SAMPLERS];
static int s_sampler_count;

/* Colour renderbuffers are emulated with textures (vitaGL gives
 * framebuffers their own depth and stencil). */
#define MAX_RENDERBUFFERS 128
typedef struct {
	GLuint name;               /* 0: free */
	GLuint tex;
	GLsizei w, h;
	GLenum format;
} renderbuffer_t;
static renderbuffer_t s_rb[MAX_RENDERBUFFERS];
static GLuint s_bound_rb;

/* The game's scissor and viewport. GXM draws past the viewport, so draws
 * get a scissor that also covers the viewport (gl_prepare_draw). */
static GLint s_scissor[4] = { 0, 0, 960, 544 };
static GLint s_viewport[4] = { 0, 0, 960, 544 };
static int s_scissor_test;                /* GL_SCISSOR_TEST as the game set it */
static int s_scissor_on = -1;             /* ... and as vitaGL has it */
static GLint s_scissor_sent[4] = { -1, -1, -1, -1 };
static unsigned s_draws_dropped;          /* nothing left to draw after clipping */

/* glPixelStorei */
static int s_unpack_alignment = 4;
static int s_unpack_row_length;

/* glFenceSync: everything is finished by glClientWaitSync anyway. */
static int s_fence;

/* The frame trace (gltrace.txt): every GL call of a frame, 3 MB at most. */
#define TRACE_SIZE 0x300000
static char *s_trace_buf;
static uint32_t s_trace_len;
static int s_trace_truncated;
static int s_trace_all_values;            /* trace up to 1024 uniform values per call, not 16 */
static int s_trace_fd = -1;

/* The shader log: lines about uniforms and samplers, written to
 * shaders.txt with the next program dump or [perf] report. */
#define SLOG_SIZE  0x8000
#define SLOG_LINES 6000
static char s_slog[SLOG_SIZE];
static int s_slog_len;
static int s_slog_lines;
static int s_shaders_txt;                 /* shaders.txt was started this run */

/* [perf] counters; a copy taken at each report gives the deltas. */
typedef struct {
	uint32_t tex_new, tex_sub, tex_compressed;
	uint32_t copytex, readpixels, fbo_binds;
	uint64_t tex_bytes, tex_us;
	uint32_t shaders, links;
	uint64_t compile_us, link_us;
} gl_stats_t;
static gl_stats_t s_stats, s_stats_prev;
static uint64_t s_perf_last;              /* time of the last report (0: none yet) */
static uint32_t s_perf_frames;            /* frames since then */
static uint32_t s_frame;                  /* frames presented */
static int s_shaders_failed, s_shaders_ok, s_links_failed, s_links_ok;

/* Constant uploads (cumulative; the _prev copies give the deltas). */
static uint32_t s_cc_sent, s_cc_sent_prev;
static uint32_t s_cc_dropped, s_cc_dropped_prev;
static uint32_t s_vsc_shaders, s_vsc_constants;
static uint64_t s_vsc_game_bytes, s_vsc_game_bytes_prev;   /* what the game uploaded to compacted vs_c */
static uint64_t s_vsc_sent_bytes, s_vsc_sent_bytes_prev;   /* what went to vitaGL */

/* vitaGL-je's counters at the last report. */
static struct {
	uint32_t bufdata_calls, buf_alloc_fails;
	uint64_t bufdata_bytes, bufsub_bytes, bufsub_copied_bytes;
	uint32_t bufsub_copied, bufsub_appended, bufsub_in_place;
	uint32_t cva_scanned_client, cva_scanned_buffer, cva_max_remembered, cva_checks;
	uint64_t cva_borrowed_bytes, cva_copied_bytes, cva_scanned_indices;
	uint64_t cva_below_low_bytes, cva_repeat_bytes, cva_samefr_bytes;
	uint64_t cva_vc_hit_bytes, cva_vc_new_bytes, cva_vc_full;
	uint32_t flips, splash_dropped, swaps, gc_overflows;
	uint32_t depth_reused, depth_new, rt_reused, rt_new;
} s_vgl_prev;
static uint32_t s_calls_prev[GL_NUM_FUNCS];

/* Texture formats seen, logged once each. */
#define MAX_TEX_FORMATS 32
static struct {
	GLint internal;
	GLenum format, type;
} s_tex_formats[MAX_TEX_FORMATS];
static int s_tex_format_count;

/* [vgl] lines, counted per source line ("source/gxm.c:816"). */
#define VGL_KEYS 160
static struct {
	char key[40];
	uint32_t count;
} s_vgl_keys[VGL_KEYS];
static int s_vgl_key_count;

/* UNSURE: purpose unknown; the binary sets it at the first presented frame
 * (0x8125ca88) and nothing reads it in 0.1.20. */
static int s_frames_started;
static int s_diag_pending;                /* the trace combo asks for a [diag] report next frame */
static int s_trace_frames = -1;           /* GLTraceFrames=1: also trace frames 300 and 900 (-1: not read yet) */

static void gl_perf_tick(void);
static void gl_diag_frame(unsigned frame);

/* ------------------------------------------------------------------ */
/* Lookups                                                             */
/* ------------------------------------------------------------------ */

/* The compacted vertex constant entry of a location, or NULL. */
static vsc_entry_t *vsc_lookup(GLint loc)
{
	if (!s_vsc_count || loc == 0 || loc == -1)
		return NULL;
	uint32_t i = (loc_hash(loc) >> 19) & (VSC_SLOTS - 1);
	for (int n = VSC_SLOTS; n; n--) {
		vsc_entry_t *e = &s_vsc[i];
		i = (i + 1) & (VSC_SLOTS - 1);
		if (e->loc == loc)
			return e;
		if (!e->loc)
			return NULL;
	}
	return NULL;
}

/* Bytes per pixel of an uncompressed upload; 0 when unknown. */
static int gl_bytes_per_pixel(GLenum format, GLenum type);
int gl_pixel_size(unsigned format, unsigned type)
{
	return gl_bytes_per_pixel(format, type);
}

static int gl_bytes_per_pixel(GLenum format, GLenum type)
{
	int comps;
	switch (format) {
	case GL_RED:
	case GL_ALPHA:
	case GL_LUMINANCE:
		comps = 1;
		break;
	case GL_LUMINANCE_ALPHA:
	case GL_RG:
		comps = 2;
		break;
	case GL_RGB:
		comps = 3;
		break;
	case GL_RGBA:
	case GL_BGRA:
		comps = 4;
		break;
	default:
		comps = 0;
		break;
	}
	switch (type) {
	case GL_UNSIGNED_BYTE:
		return comps;
	case GL_FLOAT:
		return comps * 4;
	case GL_HALF_FLOAT:
	case GL_HALF_FLOAT_OES:
		return comps * 2;
	case JE_GL_UNSIGNED_SHORT_5_6_5:
	case JE_GL_UNSIGNED_SHORT_4_4_4_4:
	case JE_GL_UNSIGNED_SHORT_5_5_5_1:
		return 2;
	default:
		return 0;
	}
}

/* ------------------------------------------------------------------ */
/* The frame trace and the shader log                                  */
/* ------------------------------------------------------------------ */

/* With the GL thread on, the loader's functions it runs ([emu] lines) and
 * vitaGL's log ([vgl] lines) write here too: one writer at a time. */
static volatile int s_trace_lock;

void gl_trace_printf(const char *fmt, ...)
{
	if (gt_on)
		while (__atomic_exchange_n(&s_trace_lock, 1, __ATOMIC_ACQUIRE))
			;
	if (!s_trace_buf || s_trace_len > TRACE_SIZE - 600) {
		s_trace_truncated = 1;
		__atomic_store_n(&s_trace_lock, 0, __ATOMIC_RELEASE);
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(s_trace_buf + s_trace_len, TRACE_SIZE - 2 - s_trace_len, fmt, ap);
	va_end(ap);
	if (n < 0) {
		__atomic_store_n(&s_trace_lock, 0, __ATOMIC_RELEASE);
		return;
	}
	/* A line that did not fit ends where the buffer does. */
	uint32_t end = TRACE_SIZE - 3, next = TRACE_SIZE - 2;
	if ((uint32_t)n <= TRACE_SIZE - 3 - s_trace_len) {
		end = s_trace_len + n;
		next = end + 1;
	}
	s_trace_buf[end] = '\n';
	s_trace_len = next;
	__atomic_store_n(&s_trace_lock, 0, __ATOMIC_RELEASE);
}

/* The values of a uniform upload under its trace line, 16 per line:
 * "  = ..." for the first line, "  [vec4 index] ..." for the others. */
void gl_trace_values(const float *v, int n)
{
	int max = s_trace_all_values ? 1024 : 16;
	if (n > max)
		n = max;
	char line[400];
	for (int row = 0; row < n; row += 16) {
		int len = 0;
		for (int i = row; ; ) {
			len += snprintf(line + len, sizeof(line) - len, "%s%g", i > row ? " " : "", (double)v[i]);
			i++;
			if (i == n || len >= 376 || i > row + 15)
				break;
		}
		if (row == 0)
			gl_trace_printf("  = %s", line);
		else
			gl_trace_printf("  [%d] %s", row >> 2, line);
	}
}

static void slog_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void slog_printf(const char *fmt, ...)
{
	if (s_slog_lines >= SLOG_LINES)
		return;
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(s_slog + s_slog_len, SLOG_SIZE - 1 - s_slog_len, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	int end = s_slog_len + n;
	if (end > SLOG_SIZE - 3)
		return;
	s_slog_len = end + 1;
	s_slog[end] = '\n';
	s_slog[end + 1] = '\0';
	s_slog_lines++;
}

/* Writes the shader log to `f`, or appends it to shaders.txt (from the
 * log thread: a card write on the game thread was a visible hitch). */
static void slog_flush(FILE *f)
{
	if (f) {
		s_shaders_txt = 1;
		fwrite(s_slog, 1, s_slog_len, f);
		fputc('\n', f);
		s_slog_len = 0;
		return;
	}
	char *text = malloc(s_slog_len + 1);
	if (text) {
		memcpy(text, s_slog, s_slog_len);
		text[s_slog_len] = '\n';
		log_file_append(SHADERS_PATH, text, s_slog_len + 1, !s_shaders_txt);
		s_shaders_txt = 1;
	}
	s_slog_len = 0;
}

/* ------------------------------------------------------------------ */
/* Uniform locations                                                   */
/* ------------------------------------------------------------------ */

/* A location vitaGL handed out. */
static void uloc_remember(GLint loc)
{
	if (loc == 0 || loc == -1 || s_uloc_off)
		return;
	uint32_t i = loc_hash(loc) >> 19;
	while (s_uloc[i]) {
		if (s_uloc[i] == loc)
			return;
		i = (i + 1) & (ULOC_SLOTS - 1);
	}
	if (s_uloc_count < ULOC_MAX) {
		s_uloc[i] = loc;
		s_uloc_count++;
		return;
	}
	s_uloc_off = 1;
	log_printf("[gl] uniform location check switched off (more than %d locations)", s_uloc_count);
}

/* 0 when an upload goes to a location vitaGL never handed out (dropped). */
static int uloc_check(GLint loc, const char *fn)
{
	static unsigned logged;
	if (loc == -1 || s_uloc_off)
		return 1;
	uint32_t i = loc_hash(loc) >> 19;
	while (s_uloc[i]) {
		if (s_uloc[i] == loc)
			return 1;
		i = (i + 1) & (ULOC_SLOTS - 1);
	}
	if (often(&logged, 30))
		log_printf("[gl] %s on location %d, which vitaGL never handed out: dropped", fn, loc);
	return 0;
}

/* An upload other than glUniform4fv: a compacted vs_c has to be sent in
 * full next time, and the constant cache forgets the location. */
static void uniform_other_upload(GLint loc)
{
	static int warned;
	vsc_entry_t *e = vsc_lookup(loc);
	if (e) {
		if (warned < 3) {
			warned++;
			log_printf("[gl] vertex constants: an upload other than glUniform4fv reached a compacted vs_c");
		}
		e->dirty = 1;
	}
	if (s_constant_cache > 0 && loc != 0 && loc != -1) {
		uint32_t i = (loc_hash(loc) >> 19) & (CC_SLOTS - 1);
		while (s_cc[i].loc) {
			if (s_cc[i].loc == loc) {
				s_cc[i].count = 0;
				return;
			}
			i = (i + 1) & (CC_SLOTS - 1);
		}
	}
}

/* ------------------------------------------------------------------ */
/* GL functions vitaGL lacks                                           */
/* ------------------------------------------------------------------ */

/* Kept for draws: see gl_prepare_draw. */
static void glo_glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
	s_scissor[0] = x;
	s_scissor[1] = y;
	s_scissor[2] = width;
	s_scissor[3] = height;
}

static void glo_glDetachShader(GLuint prog, GLuint shader)
{
}

static GLboolean glo_glIsBuffer(GLuint buffer)
{
	return buffer != 0;
}

static void glo_glGetUniformfv(GLuint prog, GLint loc, GLfloat *params)
{
	if (params)
		*params = 0;
}

static void glo_glGetUniformiv(GLuint prog, GLint loc, GLint *params)
{
	if (params)
		*params = 0;
}

static void glo_glGetTexParameteriv(GLenum target, GLenum pname, GLint *params)
{
	if (params)
		*params = 0;
}

static void glo_glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *params)
{
	if (params)
		*params = 0;
}

static void glo_glValidateProgram(GLuint prog)
{
}

static void glo_glSampleCoverage(GLclampf value, GLboolean invert)
{
}

static void *glo_glFenceSync(GLenum condition, GLbitfield flags)
{
	return &s_fence;
}

static void glo_glWaitSync(void *sync, GLbitfield flags, GLuint64 timeout)
{
}

static void glo_glDeleteSync(void *sync)
{
}

static void glo_glDrawBuffers(GLsizei n, const GLenum *bufs)
{
}

static void glo_glGetBufferPointerv(GLenum target, GLenum pname, void **params)
{
	if (params)
		*params = NULL;
}

static void glo_glBufferParameteri(GLenum target, GLenum pname, GLint param)
{
}

static void glo_glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length)
{
}

static GLenum glo_glClientWaitSync(void *sync, GLbitfield flags, GLuint64 timeout)
{
	gt_sync_loader("glClientWaitSync");     /* no wrapper */
	glFinish();
	return JE_GL_ALREADY_SIGNALED;
}

/* ------------------------------------------------------------------ */
/* [perf] lines, every 10 seconds                                      */
/* ------------------------------------------------------------------ */

#define PERF_INTERVAL_US 10000000

static void gl_perf_report(uint64_t elapsed, uint32_t frames)
{
	uint32_t fps10 = (uint32_t)((uint64_t)frames * 10000000 / (elapsed ? elapsed : 1));

	gl_stats_t d = {
		.tex_new = s_stats.tex_new - s_stats_prev.tex_new,
		.tex_sub = s_stats.tex_sub - s_stats_prev.tex_sub,
		.tex_compressed = s_stats.tex_compressed - s_stats_prev.tex_compressed,
		.copytex = s_stats.copytex - s_stats_prev.copytex,
		.readpixels = s_stats.readpixels - s_stats_prev.readpixels,
		.fbo_binds = s_stats.fbo_binds - s_stats_prev.fbo_binds,
		.tex_bytes = s_stats.tex_bytes - s_stats_prev.tex_bytes,
		.tex_us = s_stats.tex_us - s_stats_prev.tex_us,
		.shaders = s_stats.shaders - s_stats_prev.shaders,
		.links = s_stats.links - s_stats_prev.links,
		.compile_us = s_stats.compile_us - s_stats_prev.compile_us,
		.link_us = s_stats.link_us - s_stats_prev.link_us,
	};
	s_stats_prev = s_stats;

	log_printf("[perf] shader constant uploads: %u sent, %u repeats dropped | compacted vertex constants: "
	           "%u shaders (%u constants each on average), %u KB sent of the %u KB the game sent to them",
	           s_cc_sent - s_cc_sent_prev, s_cc_dropped - s_cc_dropped_prev, s_vsc_shaders,
	           s_vsc_shaders ? s_vsc_constants / s_vsc_shaders : 0,
	           (uint32_t)((s_vsc_sent_bytes - s_vsc_sent_bytes_prev) >> 10),
	           (uint32_t)((s_vsc_game_bytes - s_vsc_game_bytes_prev) >> 10));
	s_cc_sent_prev = s_cc_sent;
	s_cc_dropped_prev = s_cc_dropped;
	s_vsc_game_bytes_prev = s_vsc_game_bytes;
	s_vsc_sent_bytes_prev = s_vsc_sent_bytes;

	char warm[96];
	warm[0] = '\0';
	shaderwarm_report(warm, sizeof(warm));
	log_printf("[perf] %u.%us: %u.%u fps (frame %u) | shaders %u ok %d fail %d (%u ms), links %u (%u ms)%s | "
	           "textures %u new %u sub %u compressed, %u KB in %u ms | copytex %u readpixels %u fbo binds %u",
	           (uint32_t)(elapsed / 1000000), (uint32_t)(elapsed / 100000 % 10), fps10 / 10, fps10 % 10, s_frame,
	           d.shaders, s_shaders_ok, s_shaders_failed, (uint32_t)(d.compile_us / 1000),
	           d.links, (uint32_t)(d.link_us / 1000), warm,
	           d.tex_new, d.tex_sub, d.tex_compressed, (uint32_t)(d.tex_bytes >> 10), (uint32_t)(d.tex_us / 1000),
	           d.copytex, d.readpixels, d.fbo_binds);

	log_printf("[perf] buffers: data %u (%u KB) | sub %u KB: in place %u, appended %u, copied %u (%u KB) | alloc failures %u",
	           vgl_je_bufdata_calls - s_vgl_prev.bufdata_calls,
	           (uint32_t)((vgl_je_bufdata_bytes - s_vgl_prev.bufdata_bytes) >> 10),
	           (uint32_t)((vgl_je_bufsub_bytes - s_vgl_prev.bufsub_bytes) >> 10),
	           vgl_je_bufsub_in_place - s_vgl_prev.bufsub_in_place,
	           vgl_je_bufsub_appended - s_vgl_prev.bufsub_appended,
	           vgl_je_bufsub_copied - s_vgl_prev.bufsub_copied,
	           (uint32_t)((vgl_je_bufsub_copied_bytes - s_vgl_prev.bufsub_copied_bytes) >> 10),
	           vgl_je_buf_alloc_fails - s_vgl_prev.buf_alloc_fails);

	/* "wrong" is the total since start-up. */
	log_printf("[perf] client vertex arrays: highest index remembered %u times, scanned %u (%u from client memory, "
	           "%u indices) | checks %u, wrong %u | copied %u KB (%u KB of it below the lowest index a draw used, "
	           "%u KB from the same place as the frame before, %u KB as earlier in the frame), "
	           "%u KB read from another attribute's copy instead | kept on the GPU: %u KB used again, "
	           "%u KB put there, %u copies it had no room for",
	           vgl_je_cva_max_remembered - s_vgl_prev.cva_max_remembered,
	           vgl_je_cva_scanned_buffer + vgl_je_cva_scanned_client
	               - s_vgl_prev.cva_scanned_buffer - s_vgl_prev.cva_scanned_client,
	           vgl_je_cva_scanned_client - s_vgl_prev.cva_scanned_client,
	           (uint32_t)(vgl_je_cva_scanned_indices - s_vgl_prev.cva_scanned_indices),
	           vgl_je_cva_checks - s_vgl_prev.cva_checks,
	           vgl_je_cva_wrong,
	           (uint32_t)((vgl_je_cva_copied_bytes - s_vgl_prev.cva_copied_bytes) >> 10),
	           (uint32_t)((vgl_je_cva_below_low_bytes - s_vgl_prev.cva_below_low_bytes) >> 10),
	           (uint32_t)((vgl_je_cva_repeat_bytes - s_vgl_prev.cva_repeat_bytes) >> 10),
	           (uint32_t)((vgl_je_cva_samefr_bytes - s_vgl_prev.cva_samefr_bytes) >> 10),
	           (uint32_t)((vgl_je_cva_borrowed_bytes - s_vgl_prev.cva_borrowed_bytes) >> 10),
	           (uint32_t)((vgl_je_cva_vc_hit_bytes - s_vgl_prev.cva_vc_hit_bytes) >> 10),
	           (uint32_t)((vgl_je_cva_vc_new_bytes - s_vgl_prev.cva_vc_new_bytes) >> 10),
	           (uint32_t)(vgl_je_cva_vc_full - s_vgl_prev.cva_vc_full));
	s_vgl_prev.cva_vc_hit_bytes = vgl_je_cva_vc_hit_bytes;
	s_vgl_prev.cva_vc_new_bytes = vgl_je_cva_vc_new_bytes;
	s_vgl_prev.cva_vc_full = vgl_je_cva_vc_full;
	s_vgl_prev.cva_below_low_bytes = vgl_je_cva_below_low_bytes;
	s_vgl_prev.cva_repeat_bytes = vgl_je_cva_repeat_bytes;
	s_vgl_prev.cva_samefr_bytes = vgl_je_cva_samefr_bytes;
	s_vgl_prev.cva_max_remembered = vgl_je_cva_max_remembered;
	s_vgl_prev.cva_scanned_buffer = vgl_je_cva_scanned_buffer;
	s_vgl_prev.cva_scanned_client = vgl_je_cva_scanned_client;
	s_vgl_prev.cva_checks = vgl_je_cva_checks;
	s_vgl_prev.bufsub_in_place = vgl_je_bufsub_in_place;
	s_vgl_prev.bufsub_appended = vgl_je_bufsub_appended;
	s_vgl_prev.bufsub_copied = vgl_je_bufsub_copied;
	s_vgl_prev.bufdata_calls = vgl_je_bufdata_calls;
	s_vgl_prev.buf_alloc_fails = vgl_je_buf_alloc_fails;
	s_vgl_prev.cva_scanned_indices = vgl_je_cva_scanned_indices;
	s_vgl_prev.cva_copied_bytes = vgl_je_cva_copied_bytes;
	s_vgl_prev.cva_borrowed_bytes = vgl_je_cva_borrowed_bytes;
	s_vgl_prev.bufsub_copied_bytes = vgl_je_bufsub_copied_bytes;
	s_vgl_prev.bufdata_bytes = vgl_je_bufdata_bytes;
	s_vgl_prev.bufsub_bytes = vgl_je_bufsub_bytes;

	log_printf("[perf] display: %u swaps, %u dropped during splash, %u flips | render targets %u new %u reused | "
	           "depth buffers %u new %u reused | gc overflows %u",
	           vgl_je_swaps - s_vgl_prev.swaps, vgl_je_splash_dropped - s_vgl_prev.splash_dropped,
	           vgl_je_flips - s_vgl_prev.flips,
	           vgl_je_rt_new - s_vgl_prev.rt_new, vgl_je_rt_reused - s_vgl_prev.rt_reused,
	           vgl_je_depth_new - s_vgl_prev.depth_new, vgl_je_depth_reused - s_vgl_prev.depth_reused,
	           vgl_je_gc_overflows - s_vgl_prev.gc_overflows);
	s_vgl_prev.flips = vgl_je_flips;
	s_vgl_prev.swaps = vgl_je_swaps;
	s_vgl_prev.splash_dropped = vgl_je_splash_dropped;
	s_vgl_prev.rt_new = vgl_je_rt_new;
	s_vgl_prev.rt_reused = vgl_je_rt_reused;
	s_vgl_prev.depth_new = vgl_je_depth_new;
	s_vgl_prev.depth_reused = vgl_je_depth_reused;
	s_vgl_prev.gc_overflows = vgl_je_gc_overflows;

	struct mallinfo mi = mallinfo();
	SceKernelFreeMemorySizeInfo info = { 0 };
	info.size = sizeof(info);
	sceKernelGetFreeMemorySize(&info);
	uint32_t ram = vglMemFree(VGL_MEM_RAM);
	uint32_t vram = vglMemFree(VGL_MEM_VRAM);
	uint32_t phycont = vglMemFree(VGL_MEM_PHYCONT);
	log_printf("[perf] vitaGL free: RAM %u KB, VRAM %u KB, phycont %u KB | newlib heap %u KB used, %u KB free in arena, "
	           "%u KB never touched | system free %u KB",
	           ram >> 10, vram >> 10, phycont >> 10, mi.uordblks >> 10, mi.fordblks >> 10,
	           (_newlib_heap_size_user - mi.arena) >> 10, (unsigned)(info.size_user >> 10));

	/* The GL functions called most since the last report. */
	char line[600];
	int len = snprintf(line, sizeof(line), "[perf] calls:");
	for (int left = 12; left; left--) {
		int best = -1;
		uint32_t max = 0;
		for (int i = 0; i < GL_NUM_FUNCS; i++) {
			uint32_t n = gl_calls[i] - s_calls_prev[i];
			if (n > max) {
				best = i;
				max = n;
			}
		}
		if (best < 0)
			break;
		len += snprintf(line + len, sizeof(line) - len, " %s %u", gl_wraps[best].name + 2, max);
		s_calls_prev[best] = gl_calls[best];
		if (len > 560)
			break;
	}
	memcpy(s_calls_prev, gl_calls, sizeof(s_calls_prev));
	log_printf("%s", line);
}

/* The report reads vitaGL's statistics and memory pools: with the GL thread
 * on it is written there, in queue order (at most one is waiting). */
static struct {
	uint64_t elapsed;
	uint32_t frames;
} s_perf_job;

static void gl_perf_job(void *arg)
{
	(void)arg;
	gl_perf_report(s_perf_job.elapsed, s_perf_job.frames);
	if (s_slog_len)
		slog_flush(NULL);
}

/* Called from the frequent GL entry points and every frame: [perf] lines
 * every 10 seconds, and the shader log goes to shaders.txt with them. */
static void gl_perf_tick(void)
{
	if (gt_render_thread())
		return;                      /* the game thread's job (gl_frame_end) */
	uint64_t now = plat_time_us();
	if (!s_perf_last) {
		s_perf_last = now;
		return;
	}
	if (now - s_perf_last < PERF_INTERVAL_US)
		return;
	s_perf_job.elapsed = now - s_perf_last;
	s_perf_job.frames = s_perf_frames;
	s_perf_frames = 0;
	s_perf_last = now;
	gt_call(gl_perf_job, NULL);          /* at once when the GL thread is off */
}

void gl_perf_poll(void)
{
	gl_perf_tick();
}

/* ------------------------------------------------------------------ */
/* Textures                                                            */
/* ------------------------------------------------------------------ */

static const void *gl_repack(const void *pixels, GLsizei w, GLsizei h, GLenum format, GLenum type, void **to_free)
{
	static unsigned logged;
	int align = s_unpack_alignment;
	*to_free = NULL;
	if (!pixels || align <= 1 || s_unpack_row_length || h <= 1)
		return pixels;
	int bpp = gl_bytes_per_pixel(format, type);
	if (!bpp)
		return pixels;
	unsigned row = bpp * w;
	unsigned stride = row + align - 1;
	stride -= stride % (unsigned)align;
	if (row == stride)
		return pixels;
	uint8_t *copy = malloc(row * h);
	if (!copy)
		return pixels;
	const uint8_t *src = pixels;
	uint8_t *dst = copy;
	for (int y = 0; y < h; y++) {
		memcpy(dst, src, row);
		dst += row;
		src += stride;
	}
	if (often(&logged, 10))
		log_printf("[gl] repacked a %dx%d upload (row %u bytes, alignment %d)", w, h, row, align);
	*to_free = copy;
	return copy;
}

static void glo_glPixelStorei(GLenum pname, GLint param)
{
	/* Alignment is handled by gl_repack; vitaGL never sees it. */
	if (pname == GL_UNPACK_ALIGNMENT) {
		s_unpack_alignment = param;
		return;
	}
	if (pname == GL_PACK_ALIGNMENT)
		return;
	if (pname == GL_UNPACK_ROW_LENGTH)
		s_unpack_row_length = param;
	glPixelStorei(pname, param);
}

static void glo_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border,
                             GLenum format, GLenum type, const GLvoid *pixels)
{
	if (level == 0) {
		int i;
		for (i = 0; i < s_tex_format_count; i++)
			if (s_tex_formats[i].internal == internal && s_tex_formats[i].format == format &&
			    s_tex_formats[i].type == type)
				break;
		if (i == s_tex_format_count && s_tex_format_count < MAX_TEX_FORMATS) {
			s_tex_formats[i].internal = internal;
			s_tex_formats[i].format = format;
			s_tex_formats[i].type = type;
			s_tex_format_count++;
			log_printf("[gl] texture format %d: internal 0x%x, format 0x%x, type 0x%x (first one %dx%d)",
			           s_tex_format_count, internal, format, type, w, h);
		}
	}
	heap_mark((void *)pixels, HEAP_TEXTURE_SOURCE);
	void *copy;
	const void *data = gl_repack(pixels, w, h, format, type, &copy);
	uint64_t t0 = plat_time_us();
	glTexImage2D(target, level, internal, w, h, border, format, type, data);
	s_stats.tex_us += plat_time_us() - t0;
	s_stats.tex_new++;
	int bpp = gl_bytes_per_pixel(format, type);
	if (!bpp)
		bpp = 4;
	s_stats.tex_bytes += (int64_t)w * h * bpp;
	free(copy);
	gl_perf_tick();
}

static void glo_glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei w, GLsizei h,
                                GLenum format, GLenum type, const GLvoid *pixels)
{
	void *copy;
	const void *data = gl_repack(pixels, w, h, format, type, &copy);
	uint64_t t0 = plat_time_us();
	glTexSubImage2D(target, level, xoffset, yoffset, w, h, format, type, data);
	s_stats.tex_us += plat_time_us() - t0;
	s_stats.tex_sub++;
	int bpp = gl_bytes_per_pixel(format, type);
	if (!bpp)
		bpp = 4;
	s_stats.tex_bytes += (int64_t)w * h * bpp;
	free(copy);
}

static void glo_glCompressedTexImage2D(GLenum target, GLint level, GLenum internal, GLsizei w, GLsizei h,
                                       GLint border, GLsizei size, const void *data)
{
	uint64_t t0 = plat_time_us();
	glCompressedTexImage2D(target, level, internal, w, h, border, size, data);
	s_stats.tex_us += plat_time_us() - t0;
	s_stats.tex_bytes += size;
	s_stats.tex_compressed++;
	gl_perf_tick();
}

static void glo_glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei w,
                                          GLsizei h, GLenum format, GLsizei size, const void *data)
{
	static unsigned logged;
	if (often(&logged, 5))
		log_printf("[gl] glCompressedTexSubImage2D(%dx%d fmt 0x%x) not supported, ignored", w, h, format);
}

static void glo_glCopyTexImage2D(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei w,
                                 GLsizei h, GLint border)
{
	s_stats.copytex++;
	glCopyTexImage2D(target, level, internal, x, y, w, h, border);
}

static void glo_glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
                                    GLsizei w, GLsizei h)
{
	s_stats.copytex++;
	glCopyTexSubImage2D(target, level, xoffset, yoffset, x, y, w, h);
}

static void glo_glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, GLvoid *data)
{
	s_stats.readpixels++;
	glReadPixels(x, y, w, h, format, type, data);
}

static void glo_glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
	gt_sync_loader("glTexParameterfv");     /* the game calls this one directly (no wrapper) */
	if (pname != JE_GL_TEXTURE_BORDER_COLOR)
		glTexParameterf(target, pname, params[0]);
}

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

static void glo_glViewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
	s_viewport[0] = x;
	s_viewport[1] = y;
	s_viewport[2] = w;
	s_viewport[3] = h;
	glViewport(x, y, w, h);
}

/* The scissor test is the game's to ask for and gl_prepare_draw's to set. */
static void glo_glEnable(GLenum cap)
{
	if (cap == GL_SCISSOR_TEST) {
		s_scissor_test = 1;
		return;
	}
	if (cap == JE_GL_MULTISAMPLE || cap == JE_GL_DITHER)
		return;
	glEnable(cap);
}

static void glo_glDisable(GLenum cap)
{
	if (cap == GL_SCISSOR_TEST) {
		s_scissor_test = 0;
		return;
	}
	if (cap == JE_GL_MULTISAMPLE || cap == JE_GL_DITHER)
		return;
	glDisable(cap);
}

static GLboolean glo_glIsEnabled(GLenum cap)
{
	if (cap == GL_SCISSOR_TEST)
		return (GLboolean)s_scissor_test;
	return glIsEnabled(cap);
}

static void glo_glGetIntegerv(GLenum pname, GLint *data)
{
	static int logged;
	if (pname == JE_GL_SAMPLE_BUFFERS || pname == JE_GL_SAMPLES) {
		if (data)
			*data = 0;
		return;
	}
	if (pname == GL_SCISSOR_BOX) {
		if (data)
			memcpy(data, s_scissor, sizeof(s_scissor));
		return;
	}
	if (pname == GL_SCISSOR_TEST) {
		if (data)
			*data = s_scissor_test;
		return;
	}
	if (pname == JE_GL_DRAW_BUFFER) {
		GLint fb = 0;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
		fb = (GLint)guicache_reported_fbo((unsigned)fb);
		if (data)
			*data = fb ? GL_COLOR_ATTACHMENT0 : GL_BACK;
		return;
	}
	glGetIntegerv(pname, data);
	/* While the HUD draws into its texture, the game still sees the screen bound. */
	if (pname == GL_FRAMEBUFFER_BINDING && data)
		*data = (GLint)guicache_reported_fbo((unsigned)*data);
	GLint value = data ? *data : 0;
	if (data && pname == GL_MAX_VERTEX_UNIFORM_VECTORS && value < 256) {
		log_printf("[gl] GL_MAX_VERTEX_UNIFORM_VECTORS %d reported as 256 (GPU skinning needs more than 188)", value);
		*data = value = 256;
	}
	if (logged >= 40)
		return;
	logged++;
	log_printf("[gl] glGetIntegerv(0x%04x) -> %d", pname, value);
}

static void glo_glGetFloatv(GLenum pname, GLfloat *data)
{
	if (data && (pname == GL_SCISSOR_BOX || pname == GL_VIEWPORT)) {
		const GLint *r = pname == GL_SCISSOR_BOX ? s_scissor : s_viewport;
		for (int i = 0; i < 4; i++)
			data[i] = (GLfloat)r[i];
		return;
	}
	glGetFloatv(pname, data);
}

static GLenum glo_glGetError(void)
{
	static unsigned logged;
	GLenum err = glGetError();
	if (err && often(&logged, 50))
		log_printf("[gl] glGetError -> 0x%04x", err);
	return err;
}

static void glo_glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a)
{
	static unsigned logged;
	if (often(&logged, 3))
		log_printf("[gl] blend colour requested at frame %u: %.3f %.3f %.3f %.3f", gl_frame_number(), r, g, b, a);
}

static void glo_glGetShaderPrecisionFormat(GLenum shadertype, GLenum precisiontype, GLint *range, GLint *precision)
{
	if (precisiontype <= JE_GL_HIGH_FLOAT) {
		/* the float precisions: IEEE single */
		if (range) {
			range[0] = 127;
			range[1] = 127;
		}
		if (precision)
			*precision = 23;
	} else {
		if (range) {
			range[0] = 31;
			range[1] = 30;
		}
		if (precision)
			*precision = 0;
	}
}

static const GLubyte *glo_glGetString(GLenum name)
{
	static int logged;
	if (logged < 24) {
		uintptr_t lr = (uintptr_t)__builtin_return_address(0);
		logged++;
		so_module_t *m = so_find_by_addr(lr);
		if (m)
			log_printf("[gl] glGetString(0x%04x) from %s + 0x%x", name, m->name, lr - m->base);
		else
			log_printf("[gl] glGetString(0x%04x) from 0x%08x", name, lr);
	}
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"Imagination Technologies";
	case GL_RENDERER:
		return (const GLubyte *)"PowerVR SGX 543MP4 (vitaGL)";
	case GL_VERSION:
		return (const GLubyte *)"OpenGL ES 2.0 vitaGL";
	case GL_EXTENSIONS:
		return (const GLubyte *)"GL_OES_depth24 GL_OES_packed_depth_stencil GL_EXT_packed_depth_stencil "
		       "GL_OES_rgb8_rgba8 GL_OES_texture_npot GL_OES_vertex_array_object GL_OES_mapbuffer "
		       "GL_EXT_map_buffer_range GL_OES_element_index_uint GL_OES_framebuffer_object "
		       "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_dxt1 "
		       "GL_EXT_texture_compression_dxt3 GL_EXT_texture_compression_dxt5 "
		       "GL_EXT_texture_format_BGRA8888 GL_EXT_read_format_bgra GL_OES_compressed_ETC1_RGB8_texture";
	case GL_SHADING_LANGUAGE_VERSION:
		return (const GLubyte *)"OpenGL ES GLSL ES 1.00";
	default:
		return glGetString(name);
	}
}

/* ------------------------------------------------------------------ */
/* Framebuffers and renderbuffers                                      */
/* ------------------------------------------------------------------ */

static void glo_glBindFramebuffer(GLenum target, GLuint fb)
{
	s_stats.fbo_binds++;
	/* While the HUD draws into its own texture (guicache.c), the screen is that texture. */
	fb = guicache_bind_target(fb);
	glBindFramebuffer(target, fb);
}

/* Blend factors go through guicache.c, which keeps the game's and gives the
 * HUD's texture coverage alpha while the HUD draws into it. */
static void note_constant_blend(GLenum src, GLenum dst, GLenum sa, GLenum da) {
	static unsigned logged;
	/* GLES constant colour, inverse colour, alpha and inverse alpha. */
	if (((src - 0x8001u) <= 3 || (dst - 0x8001u) <= 3 ||
	     (sa - 0x8001u) <= 3 || (da - 0x8001u) <= 3) && logged < 8) {
		logged++;
		log_printf("[gl] constant blend factors at frame %u: %x %x %x %x",
		           gl_frame_number(), src, dst, sa, da);
	}
}

static void glo_glBlendFunc(GLenum src, GLenum dst)
{
	note_constant_blend(src, dst, src, dst);
	guicache_blend_func(src, dst);
}

static void glo_glBlendFuncSeparate(GLenum src, GLenum dst, GLenum src_a, GLenum dst_a)
{
	note_constant_blend(src, dst, src_a, dst_a);
	guicache_blend_func_separate(src, dst, src_a, dst_a);
}

static GLenum glo_glCheckFramebufferStatus(GLenum target)
{
	static unsigned logged;
	GLenum status = glCheckFramebufferStatus(target);
	if (status != GL_FRAMEBUFFER_COMPLETE && often(&logged, 50))
		log_printf("[gl] framebuffer incomplete: 0x%04x", status);
	return status;
}

/* vitaGL gives every framebuffer its own depth and stencil buffer, so only
 * colour attachment 0 is passed on. */
static void glo_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
{
	static unsigned logged_other, logged_depth;
	if (attachment == GL_COLOR_ATTACHMENT0) {
		glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, textarget, texture, level);
		return;
	}
	if (attachment != GL_DEPTH_ATTACHMENT && attachment != GL_STENCIL_ATTACHMENT &&
	    attachment != JE_GL_DEPTH_STENCIL_ATTACHMENT) {
		if (often(&logged_other, 5))
			log_printf("[gl] framebuffer attachment 0x%x ignored", attachment);
		return;
	}
	if (texture && often(&logged_depth, 10))
		log_printf("[gl] depth/stencil texture %u attachment ignored (vitaGL gives framebuffers their own)", texture);
}

static renderbuffer_t *rb_find(GLuint name)
{
	for (int i = 0; i < MAX_RENDERBUFFERS; i++)
		if (s_rb[i].name == name)
			return &s_rb[i];
	return NULL;
}

static void glo_glBindRenderbuffer(GLenum target, GLuint rb)
{
	s_bound_rb = rb;
	glBindRenderbuffer(target, rb);
}

/* A colour renderbuffer becomes a texture of its size, attached in its
 * place by glFramebufferRenderbuffer. */
static void rb_color_storage(GLenum format, GLsizei w, GLsizei h)
{
	static unsigned logged_full, logged;
	renderbuffer_t *r = s_bound_rb ? rb_find(s_bound_rb) : NULL;
	if (!r) {
		int i = 0;
		while (s_rb[i].name) {
			if (++i == MAX_RENDERBUFFERS) {
				if (often(&logged_full, 5))
					log_printf("[gl] too many colour renderbuffers");
				return;
			}
		}
		r = &s_rb[i];
		r->name = s_bound_rb;
	}
	if (r->tex) {
		if (r->w == w && r->h == h)
			goto done;
		glDeleteTextures(1, &r->tex);
		r->tex = 0;
	}
	GLint bound = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glGenTextures(1, &r->tex);
	glBindTexture(GL_TEXTURE_2D, r->tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, bound);
done:
	r->w = w;
	r->h = h;
	r->format = format;
	if (often(&logged, 40))
		log_printf("[gl] colour renderbuffer 0x%x (%dx%d, format 0x%x) -> texture %u", r->name, w, h, format, r->tex);
	if (gl_tracing)
		gl_trace_printf("  [emu] renderbuffer 0x%x %dx%d fmt 0x%x -> texture %u", r->name, w, h, format, r->tex);
}

/* Depth and stencil formats go to vitaGL; colour ones are emulated. */
static int is_depth_stencil_format(GLenum format)
{
	switch (format) {
	case GL_DEPTH_COMPONENT:
	case GL_DEPTH_COMPONENT16:
	case GL_DEPTH_COMPONENT24:
	case GL_DEPTH_COMPONENT32:
	case JE_GL_DEPTH_STENCIL:
	case GL_DEPTH24_STENCIL8:
	case JE_GL_DEPTH_COMPONENT32F:
	case JE_GL_DEPTH32F_STENCIL8:
	case JE_GL_STENCIL_INDEX1:
	case JE_GL_STENCIL_INDEX4:
	case GL_STENCIL_INDEX8:
	case JE_GL_STENCIL_INDEX16:
		return 1;
	default:
		return 0;
	}
}

static void glo_glRenderbufferStorage(GLenum target, GLenum format, GLsizei w, GLsizei h)
{
	if (!is_depth_stencil_format(format)) {
		rb_color_storage(format, w, h);
		return;
	}
	glRenderbufferStorage(target, format, w, h);
}

static void glo_glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum format, GLsizei w, GLsizei h)
{
	gt_sync_loader("glRenderbufferStorageMultisample");   /* no wrapper */
	if (!is_depth_stencil_format(format)) {
		rb_color_storage(format, w, h);
		return;
	}
	glRenderbufferStorage(target, format, w, h);
}

static void glo_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb)
{
	static unsigned logged_early, logged_other;
	if (attachment - GL_COLOR_ATTACHMENT0 < 16) {
		if (attachment != GL_COLOR_ATTACHMENT0) {
			if (often(&logged_other, 5))
				log_printf("[gl] colour attachment %u ignored (one render target only)", attachment - GL_COLOR_ATTACHMENT0);
			return;
		}
		if (!rb) {
			glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
			return;
		}
		renderbuffer_t *r = rb_find(rb);
		if (r && r->tex) {
			glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r->tex, 0);
			if (gl_tracing)
				gl_trace_printf("  [emu] -> glFramebufferTexture2D(COLOR0, texture %u)", r->tex);
			return;
		}
		if (often(&logged_early, 10))
			log_printf("[gl] colour renderbuffer 0x%x attached before it has storage", rb);
		return;
	}
	glFramebufferRenderbuffer(target, attachment, rbtarget, rb);
}

static void glo_glDeleteRenderbuffers(GLsizei n, const GLuint *rbs)
{
	for (int i = 0; i < n; i++) {
		GLuint rb = rbs[i];
		if (rb) {
			renderbuffer_t *r = rb_find(rb);
			if (r) {
				if (r->tex)
					glDeleteTextures(1, &r->tex);
				memset(r, 0, sizeof(*r));
			}
		}
		if (s_bound_rb == rb)
			s_bound_rb = 0;
	}
	glDeleteRenderbuffers(n, rbs);
}

static void glo_glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
	gt_sync_loader("glGetRenderbufferParameteriv");       /* no wrapper; the GL thread binds renderbuffers */
	if (!params)
		return;
	renderbuffer_t *r = s_bound_rb ? rb_find(s_bound_rb) : NULL;
	if (r) {
		switch (pname) {
		case JE_GL_RENDERBUFFER_WIDTH:
			*params = r->w;
			return;
		case JE_GL_RENDERBUFFER_HEIGHT:
			*params = r->h;
			return;
		case JE_GL_RENDERBUFFER_INTERNAL_FORMAT:
			*params = r->format;
			return;
		case JE_GL_RENDERBUFFER_RED_SIZE ... JE_GL_RENDERBUFFER_ALPHA_SIZE:
			*params = 8;
			return;
		}
	}
	*params = 0;
}

/* ------------------------------------------------------------------ */
/* Draws                                                               */
/* ------------------------------------------------------------------ */

static int gl_prepare_draw(int is_draw)
{
	static unsigned clip_logged;
	int tw = 0, th = 0;
	vglJeWriteTargetSize(&tw, &th);
	GLint x = 0, y = 0, w = tw, h = th;
	int on;

	if (tw <= 0 || th <= 0) {
		/* target size unknown: the game's scissor as it is */
		if (!s_scissor_test)
			goto off;
		x = s_scissor[0];
		y = s_scissor[1];
		w = s_scissor[2];
		h = s_scissor[3];
		on = s_scissor_test;
		goto set;
	}
	if (s_scissor_test) {
		int right = s_scissor[0] + s_scissor[2], top = s_scissor[1] + s_scissor[3];
		if (right > tw)
			right = tw;
		if (top > th)
			top = th;
		x = s_scissor[0] > 0 ? s_scissor[0] : 0;
		y = s_scissor[1] > 0 ? s_scissor[1] : 0;
		if (x >= right)
			goto drop;
		w = right - x;
		h = y < top ? top - y : 0;
	}
	if (is_draw) {
		int right = s_viewport[0] + s_viewport[2], top = s_viewport[1] + s_viewport[3];
		if (right > x + w)
			right = x + w;
		if (top > y + h)
			top = y + h;
		if (x < s_viewport[0])
			x = s_viewport[0];
		if (y < s_viewport[1])
			y = s_viewport[1];
		if (x >= right)
			goto drop;
		w = right - x;
		h = y < top ? top - y : 0;
	}
	if (h <= 0)
		goto drop;
	if (x <= 0 && y <= 0 && x + w >= tw && y + h >= th)
		goto off;
	on = 1;
set:
	if (x != s_scissor_sent[0] || y != s_scissor_sent[1] || w != s_scissor_sent[2] || h != s_scissor_sent[3]) {
		glScissor(x, y, w, h);
		s_scissor_sent[0] = x;
		s_scissor_sent[1] = y;
		s_scissor_sent[2] = w;
		s_scissor_sent[3] = h;
	}
	if (on != s_scissor_on) {
		glEnable(GL_SCISSOR_TEST);
		s_scissor_on = on;
	}
	if (!is_draw)
		return 1;
	if (s_scissor_test && x == s_scissor[0] && y == s_scissor[1] && w == s_scissor[2] && h == s_scissor[3])
		return 1;
	if (clip_logged++ == 0)
		log_printf("[gl] first draw clipped to its viewport (%d, %d, %d x %d in a %d x %d target): GXM would draw past it",
		           s_viewport[0], s_viewport[1], s_viewport[2], s_viewport[3], tw, th);
	return 1;
off:
	if (s_scissor_on) {
		glDisable(GL_SCISSOR_TEST);
		s_scissor_on = 0;
	}
	return 1;
drop:
	s_draws_dropped++;
	return 0;
}

static void glo_glClear(GLbitfield mask)
{
	if (gl_prepare_draw(0))
		glClear(mask);
}

/* A program's jeDebug uniform, when marked for it, goes back to 0. */
static void gl_debug_uniform_reset(void)
{
	GLuint prog = s_cur_prog;
	if (prog < MAX_NAMES && s_prog_debug_loc[prog] && s_prog_debug_reset[prog]) {
		glUniform4f(s_prog_debug_loc[prog], 0, 0, 0, 0);
		s_prog_debug_reset[prog] = 0;
	}
}

static void glo_glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices)
{
	gl_debug_uniform_reset();
	if (gl_prepare_draw(1))
		glDrawElements(mode, count, type, indices);
}

static void glo_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{
	gl_debug_uniform_reset();
	if (gl_prepare_draw(1))
		glDrawArrays(mode, first, count);
}

/* ------------------------------------------------------------------ */
/* Uniforms                                                            */
/* ------------------------------------------------------------------ */

static void cc_reset(void)
{
	for (int i = 0; i < CC_SLOTS; i++) {
		free(s_cc[i].values);
		s_cc[i] = (cc_entry_t){ 0 };
	}
	s_cc_count = 0;
}

static void cc_read_setting(void)
{
	if (s_constant_cache >= 0)
		return;
	int on = cfg_get_int("ConstantCache", 1);
	s_constant_cache = on ? 1 : 0;
	log_printf("[gl] repeated shader constants: %s", on ? "dropped" : "sent anyway (settings.ini)");
}

static void vsc_upload_entry(vsc_entry_t *e, GLsizei count, const GLfloat *v, int packed)
{
	float tmp[VSC_BLOCK][4];
	const vsc_map_t *map = e->map;
	const float (*send)[4];
	s_vsc_game_bytes += (uint64_t)count * 16;
	if (!e->cache) {
		memset(tmp, 0, map->count * 16);
		for (int i = 0; i < map->count; i++)
			if (map->reg[i] < count)
				memcpy(tmp[i], v + (packed ? i : map->reg[i]) * 4, 16);
		send = tmp;
	} else {
		int changed = e->dirty;
		e->dirty = 0;
		for (int i = 0; i < map->count; i++) {
			const GLfloat *src = v + (packed ? i : map->reg[i]) * 4;
			if (map->reg[i] < count && memcmp(e->cache[i], src, 16)) {
				memcpy(e->cache[i], src, 16);
				changed = 1;
			}
		}
		if (!changed && s_constant_cache > 0) {
			s_cc_dropped++;
			return;
		}
		send = e->cache;
	}
	s_cc_sent++;
	s_vsc_sent_bytes += (int64_t)map->count * 16;
	glUniform4fv(e->loc, map->count, (const GLfloat *)send);
}

/* 0 when the location is not a compacted vs_c. */
static int vsc_upload(GLint loc, GLsizei count, const GLfloat *v)
{
	vsc_entry_t *e = vsc_lookup(loc);
	if (!e)
		return 0;
	if (v && count > 0)
		vsc_upload_entry(e, count, v, 0);
	return 1;
}

int gl_vsc_regs(int loc, const uint8_t **regs)
{
	vsc_entry_t *e = vsc_lookup(loc);
	if (!e)
		return 0;
	*regs = e->map->reg;
	return e->map->count;
}

/* GL thread: glUniform4fv(loc, count, ...) to a compacted vs_c, with only the
 * registers gl_vsc_regs named, in that order. */
void gl_vsc_upload_packed(int loc, int count, const float *vals)
{
	if (!uloc_check(loc, "glUniform4fv"))
		return;
	cc_read_setting();
	vsc_entry_t *e = vsc_lookup(loc);
	if (!e) {
		static unsigned logged;
		if (often(&logged, 5))
			log_printf("[glthread] packed vertex constants for location %d, which has no table entry: dropped", loc);
		return;
	}
	vsc_upload_entry(e, count, vals, 1);
}

static void glo_glUniform4fv(GLint loc, GLsizei count, const GLfloat *v)
{
	if (!uloc_check(loc, "glUniform4fv"))
		return;
	cc_read_setting();
	if (vsc_upload(loc, count, v))
		return;
	if (s_constant_cache && loc != 0 && loc != -1 && v && count > 0) {
		size_t bytes = count * 16;
		uint32_t i = (loc_hash(loc) >> 19) & (CC_SLOTS - 1);
		cc_entry_t *home = &s_cc[i];
		while (s_cc[i].loc) {
			cc_entry_t *e = &s_cc[i];
			if (e->loc == loc) {
				void *p = e->values;
				if (e->count == count) {
					if (!memcmp(p, v, bytes)) {
						s_cc_dropped++;
						return;
					}
				} else {
					p = realloc(p, bytes);
					if (!p)
						goto send;
					e->count = count;
					e->values = p;
				}
				memcpy(p, v, bytes);
				goto send;
			}
			i = (i + 1) & (CC_SLOTS - 1);
		}
		cc_entry_t *e = &s_cc[i];
		if (s_cc_count >= CC_MAX) {
			cc_reset();
			e = home;
		}
		e->values = malloc(bytes);
		if (e->values) {
			memcpy(e->values, v, bytes);
			e->loc = loc;
			e->count = count;
			s_cc_count++;
		}
	}
send:
	s_cc_sent++;
	glUniform4fv(loc, count, v);
}

static void glo_glUniform1f(GLint loc, GLfloat v0)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniform1f"))
		glUniform1f(loc, v0);
}

static void glo_glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniform4f"))
		glUniform4f(loc, v0, v1, v2, v3);
}

static void glo_glUniform1fv(GLint loc, GLsizei count, const GLfloat *v)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniform1fv"))
		glUniform1fv(loc, count, v);
}

static void glo_glUniform2fv(GLint loc, GLsizei count, const GLfloat *v)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniform2fv"))
		glUniform2fv(loc, count, v);
}

static void glo_glUniform3fv(GLint loc, GLsizei count, const GLfloat *v)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniform3fv"))
		glUniform3fv(loc, count, v);
}

static void glo_glUniformMatrix2fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniformMatrix2fv"))
		glUniformMatrix2fv(loc, count, transpose, v);
}

static void glo_glUniformMatrix3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniformMatrix3fv"))
		glUniformMatrix3fv(loc, count, transpose, v);
}

static void glo_glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *v)
{
	uniform_other_upload(loc);
	if (uloc_check(loc, "glUniformMatrix4fv"))
		glUniformMatrix4fv(loc, count, transpose, v);
}

/* The sampler of a location (set up at link time), or NULL. The newest
 * entry wins. */
static sampler_t *sampler_find(GLint loc)
{
	for (int i = s_sampler_count - 1; i >= 0; i--)
		if (s_samplers[i].loc == loc)
			return &s_samplers[i];
	return NULL;
}

/* vitaGL ties ps_texture_sN to texture stage N: a sampler stays there
 * whatever unit the game names. */
static void glo_glUniform1i(GLint loc, GLint v)
{
	static unsigned logged;
	uniform_other_upload(loc);
	if (!uloc_check(loc, "glUniform1i"))
		return;
	const char *tag = "";
	sampler_t *s = sampler_find(loc);
	if (s && s->unit >= 0) {
		if (v != s->unit) {
			if (often(&logged, 20))
				log_printf("[gl] the game set a sampler of stage %d to unit %d, kept at %d", s->unit, v, s->unit);
			v = s->unit;
		}
		tag = " sampler";
	}
	slog_printf("  glUniform1i(%d, %d)%s", loc, v, tag);
	glUniform1i(loc, v);
}

static void glo_glUniform1iv(GLint loc, GLsizei count, const GLint *v)
{
	static unsigned logged;
	uniform_other_upload(loc);
	if (!uloc_check(loc, "glUniform1iv"))
		return;
	sampler_t *s = sampler_find(loc);
	if (s && s->unit >= 0) {
		GLint unit = s->unit;
		GLint first = v ? v[0] : 0;
		if (v && count > 0 && first != unit && often(&logged, 20))
			log_printf("[gl] the game set a sampler of stage %d to unit %d (array call), kept at %d", unit, first, unit);
		slog_printf("  glUniform1iv(%d, %d, %d) sampler", loc, count, first);
		glUniform1iv(loc, 1, &unit);
		return;
	}
	slog_printf("  glUniform1iv(%d, %d, %d)", loc, count, v && count ? v[0] : 0);
	glUniform1iv(loc, count, v);
}

static GLint glo_glGetUniformLocation(GLuint prog, const GLchar *name)
{
	static int logged_full;
	GLint loc = glGetUniformLocation(prog, name);
	uloc_remember(loc);
	if (!name || prog >= MAX_NAMES) {
		if (!name)
			name = "(null)";
	} else {
		/* A compacted vertex shader's constant block gets a table entry. */
		const vsc_map_t *map = s_prog_map[prog];
		if (map && (!strcmp(name, "vs_c") || !strcmp(name, "vs_c[0]")) && loc != 0 && loc != -1) {
			vsc_entry_t *e = vsc_lookup(loc);
			if (!e) {
				if (s_vsc_count >= VSC_SLOTS - 1) {
					if (logged_full < 1) {
						logged_full++;
						log_printf("[gl] vertex constants: location table full, program %u draws wrongly", prog);
					}
					goto out;
				}
				uint32_t i = (loc_hash(loc) >> 19) & (VSC_SLOTS - 1);
				while (s_vsc[i].loc)
					i = (i + 1) & (VSC_SLOTS - 1);
				s_vsc_count++;
				e = &s_vsc[i];
			} else if (e->prog == prog && e->map == map) {
				goto out;
			}
			free(e->cache);
			e->loc = loc;
			e->prog = prog;
			e->map = map;
			e->cache = calloc(map->count, 16);
			e->dirty = 1;
		}
	}
out:
	slog_printf("  program %u: uniform %s -> %d", prog, name, loc);
	return loc;
}

/* A program is relinked or deleted: its vs_c entries go, the table is
 * rebuilt without them. */
static void vsc_forget_program(GLuint prog)
{
	static vsc_entry_t keep[VSC_SLOTS];
	int n = 0;
	for (int i = 0; i < VSC_SLOTS; i++) {
		vsc_entry_t *e = &s_vsc[i];
		if (!e->loc)
			continue;
		if (e->prog == prog)
			free(e->cache);
		else
			keep[n++] = *e;
	}
	memset(s_vsc, 0, sizeof(s_vsc));
	s_vsc_count = 0;
	for (int k = 0; k < n; k++) {
		uint32_t i = (loc_hash(keep[k].loc) >> 19) & (VSC_SLOTS - 1);
		while (s_vsc[i].loc)
			i = (i + 1) & (VSC_SLOTS - 1);
		s_vsc[i] = keep[k];
		s_vsc_count = n;
	}
}

/* ------------------------------------------------------------------ */
/* Shaders and programs                                                */
/* ------------------------------------------------------------------ */

static GLuint glo_glCreateShader(GLenum type)
{
	GLuint shader = glCreateShader(type);
	if (shader < MAX_NAMES)
		s_shader_is_vs[shader] = type == GL_VERTEX_SHADER;
	return shader;
}

static void glo_glDeleteShader(GLuint shader)
{
	if (shader < MAX_NAMES) {
		free(s_shader_src[shader]);
		s_shader_src[shader] = NULL;
	}
	glDeleteShader(shader);
}

static GLboolean glo_glIsShader(GLuint shader)
{
	return shader != 0;
}

static void glo_glAttachShader(GLuint prog, GLuint shader)
{
	if ((prog | shader) < MAX_NAMES) {
		if (s_shader_is_vs[shader])
			s_prog_vs[prog] = shader;
		else
			s_prog_fs[prog] = shader;
	}
	glAttachShader(prog, shader);
}

static void glo_glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length)
{
	char *src, *end;
	if (count < 1) {
		src = malloc(1);
		if (!src) {
			glShaderSource(shader, count, string, length);
			return;
		}
		end = src;
	} else {
		size_t total = 0;
		for (int i = 0; i < count; i++)
			total += length && length[i] >= 0 ? (size_t)length[i] : strlen(string[i]);
		src = malloc(total + 1);
		if (!src) {
			glShaderSource(shader, count, string, length);
			return;
		}
		end = src;
		for (int i = 0; i < count; i++) {
			size_t n = length && length[i] >= 0 ? (size_t)length[i] : strlen(string[i]);
			memcpy(end, string[i], n);
			end += n;
		}
	}
	*end = '\0';

	char *rewritten = glsl_translate(src, shader < MAX_NAMES ? s_shader_is_vs[shader] : 0);
	if (rewritten) {
		free(src);
		s_glsl_rewritten++;
		src = rewritten;
	}
	if (s_compact_constants < 0) {
		int on = cfg_get_int("CompactConstants", 1);
		s_compact_constants = on ? 1 : 0;
		log_printf("[gl] vertex shader constants: %s",
		           on ? "each shader gets the ones it reads" : "the whole block (settings.ini)");
	}
	const GLchar *one;
	if (shader >= MAX_NAMES) {
		one = src;
		glShaderSource(shader, 1, &one, NULL);
		free(src);
		return;
	}
	s_shader_map[shader] = NULL;
	if (s_compact_constants && s_shader_is_vs[shader]) {
		vsc_map_t map;
		char *compact = glsl_compact_constants(src, map.reg, &map.count);
		vsc_map_t *kept;
		if (!compact || !(kept = malloc(sizeof(*kept)))) {
			free(compact);
		} else {
			*kept = map;
			s_shader_map[shader] = kept;
			free(src);
			s_vsc_shaders++;
			s_vsc_constants += map.count;
			src = compact;
		}
	}
	one = src;
	glShaderSource(shader, 1, &one, NULL);
	free(s_shader_src[shader]);
	s_shader_src[shader] = src;
}

static void glo_glCompileShader(GLuint shader)
{
	gl_perf_tick();
	uint64_t t0 = plat_time_us();
	uint8_t phase = g_phase;
	g_phase = PH_SHADER;
	glCompileShader(shader);
	g_phase = phase;
	uint64_t us = plat_time_us() - t0;
	s_stats.compile_us += us;
	s_stats.shaders++;

	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (ok) {
		s_shaders_ok++;
		const char *source = shader < MAX_NAMES ? s_shader_src[shader] : NULL;
		if (source) {
			uint32_t hash = 2166136261u;
			for (const unsigned char *p = (const unsigned char *)source; *p; ++p)
				hash = (hash ^ *p) * 16777619u;
			log_printf("[gl] shader %u source=%08x compile=%u us", shader, hash, (uint32_t)us);
		}
		return;
	}
	s_shaders_failed++;
	char info[1024];
	memset(info, 0, sizeof(info));
	GLsizei len = 0;
	glGetShaderInfoLog(shader, sizeof(info) - 1, &len, info);
	log_printf("[gl] shader %u FAILED to compile (%d failed so far): %s", shader, s_shaders_failed, info);
	/* The source of the first dozen failures, line by line. */
	if (shader >= MAX_NAMES || s_shaders_failed >= 13)
		return;
	const char *s = s_shader_src[shader];
	if (!s || !*s)
		return;
	for (int line = 1; ; line++) {
		const char *nl = strchr(s, '\n');
		int n = nl ? nl - s : (int)strlen(s);
		if (n > 299)
			n = 300;
		log_printf("[glsl] %3d| %.*s", line, n, s);
		if (!nl || !nl[1] || line + 1 == 400)
			return;
		s = nl + 1;
	}
}

static const char *const s_param_category[5] = { "attribute", "uniform", "sampler", "aux", "ubo" };

/* What vitaGL's compiler made of a shader: its GXM parameters. */
static void dump_gxp(FILE *f, const char *what, const SceGxmProgram *p)
{
	if (!p) {
		fprintf(f, "---- %s compiled: none\n", what);
		return;
	}
	unsigned n = sceGxmProgramGetParameterCount(p);
	fprintf(f, "---- %s compiled: %u parameters, default uniform buffer %u bytes\n", what, n,
	        (unsigned)sceGxmProgramGetDefaultUniformBufferSize(p));
	for (unsigned i = 0; i < n; i++) {
		const SceGxmProgramParameter *pp = sceGxmProgramGetParameter(p, i);
		unsigned cat = sceGxmProgramParameterGetCategory(pp);
		const char *name = sceGxmProgramParameterGetName(pp);
		fprintf(f, "  %-26s %-9s type %u x%u array %u reg %u container %u semantic %u/%u\n", name,
		        cat < 5 ? s_param_category[cat] : "?",
		        (unsigned)sceGxmProgramParameterGetType(pp), (unsigned)sceGxmProgramParameterGetComponentCount(pp),
		        (unsigned)sceGxmProgramParameterGetArraySize(pp), (unsigned)sceGxmProgramParameterGetResourceIndex(pp),
		        (unsigned)sceGxmProgramParameterGetContainerIndex(pp), (unsigned)sceGxmProgramParameterGetSemantic(pp),
		        (unsigned)sceGxmProgramParameterGetSemanticIndex(pp));
	}
}

/* Every program's sources (and what vitaGL compiled them to) go to
 * shaders.txt once. The text is put together in memory and written by the
 * log thread: written here, on the game thread, it held up the frame that
 * met a new material for 170 to 700 ms (v0.1.31 log). */
static void dump_program(GLuint prog, int ok)
{
	s_prog_dumped[prog] = 1;
	int truncate = !s_shaders_txt;
	char *text = NULL;
	size_t text_len = 0;
	FILE *f = open_memstream(&text, &text_len);
	if (!f)
		return;
	if (s_slog_len)
		slog_flush(f);
	unsigned vs = s_prog_vs[prog], fs = s_prog_fs[prog];
	fprintf(f, "==== program %u (vertex shader %u, fragment shader %u)%s ====\n", prog, vs, fs, ok ? "" : " LINK FAILED");
	fprintf(f, "---- vertex ----\n%s\n", vs && s_shader_src[vs] ? s_shader_src[vs] : "(source not kept)");
	fprintf(f, "---- fragment ----\n%s\n", fs && s_shader_src[fs] ? s_shader_src[fs] : "(source not kept)");
	if (ok) {
		const SceGxmProgram *vp = NULL, *fp = NULL;
		vglJeProgramGxp(prog, &vp, &fp);
		dump_gxp(f, "vertex", vp);
		dump_gxp(f, "fragment", fp);
	}
	fputc('\n', f);
	fclose(f);
	if (text != NULL && text_len != 0) {
		log_file_append(SHADERS_PATH, text, (int)text_len, truncate);
		s_shaders_txt = 1;
	} else {
		free(text);
	}
}

static void glo_glLinkProgram(GLuint prog)
{
	cc_reset();
	if (s_vsc_count)
		vsc_forget_program(prog);
	if (prog < MAX_NAMES)
		s_prog_map[prog] = s_prog_vs[prog] < MAX_NAMES ? s_shader_map[s_prog_vs[prog]] : NULL;

	uint64_t t0 = plat_time_us();
	uint8_t phase = g_phase;
	g_phase = PH_SHADER;
	glLinkProgram(prog);
	g_phase = phase;
	uint64_t us = plat_time_us() - t0;
	s_stats.links++;
	s_stats.link_us += us;

	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		s_links_failed++;
		char info[1024];
		memset(info, 0, sizeof(info));
		GLsizei len = 0;
		glGetProgramInfoLog(prog, sizeof(info) - 1, &len, info);
		log_printf("[gl] program %u FAILED to link (%d so far): %s", prog, s_links_failed, info);
	} else {
		s_links_ok++;
		if (us > 300000)
			log_printf("[gl] program %u linked in %u ms", prog, (uint32_t)(us / 1000));
	}
	if (prog < MAX_NAMES && !s_prog_dumped[prog])
		dump_program(prog, ok);
	if (!ok)
		return;

	/* Point the samplers at their stages and remember them (glUniform1i). */
	int pointed = 0;
	for (int stage = 0; stage < 16; stage++) {
		char name[32];
		snprintf(name, sizeof(name), "ps_texture_s%d", stage);
		GLint loc = glGetUniformLocation(prog, name);
		if (loc == 0 || loc == -1)
			continue;
		uloc_remember(loc);
		glUniform1i(loc, stage);
		pointed++;
		sampler_t *s = sampler_find(loc);
		if ((!s || s->unit != stage) && s_sampler_count < MAX_SAMPLERS) {
			s_samplers[s_sampler_count].loc = loc;
			s_samplers[s_sampler_count].unit = stage;
			s_sampler_count++;
		}
	}
	GLint debug = glGetUniformLocation(prog, "jeDebug");
	uloc_remember(debug);
	if (prog < MAX_NAMES) {
		s_prog_debug_loc[prog] = debug == -1 ? 0 : debug;
		s_prog_debug_reset[prog] = 0;
	}
	if (pointed)
		slog_printf("  [loader] program %u: %d sampler%s pointed at their stages", prog, pointed, pointed != 1 ? "s" : "");
}

static void glo_glDeleteProgram(GLuint prog)
{
	cc_reset();
	if (s_vsc_count)
		vsc_forget_program(prog);
	if (prog < MAX_NAMES)
		s_prog_map[prog] = NULL;
	glDeleteProgram(prog);
}

static void glo_glUseProgram(GLuint prog)
{
	s_cur_prog = prog;
	glUseProgram(prog);
}

/* ------------------------------------------------------------------ */
/* Hooks vitaGL calls                                                  */
/* ------------------------------------------------------------------ */

/* vitaGL's log lines. A source line ("source/gxm.c:816") that keeps
 * coming is logged 6 times, then at every power of two and every 4096. */
void je_vgl_log(const char *fmt, ...)
{
	char line[512], key[40];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	size_t len = strlen(line);
	while (len && line[len - 1] == '\n')
		line[--len] = '\0';

	/* the key: the line up to its second colon */
	int n = 0, colons = 0;
	for (char c = line[0]; c && n < (int)sizeof(key) - 1; c = line[n]) {
		if (c == ':' && ++colons == 2)
			break;
		key[n++] = c;
	}
	key[n] = '\0';

	int count = s_vgl_key_count;
	for (int i = 0; i < count; i++) {
		if (strcmp(s_vgl_keys[i].key, key))
			continue;
		uint32_t seen = ++s_vgl_keys[i].count;
		if (gl_tracing)
			gl_trace_printf("  [vgl] %s", line);
		if (seen <= 6)
			log_printf("[vgl] %s", line);
		else if (!(seen & (seen - 1)) || !(seen & 0xfff))
			log_printf("[vgl] %s (seen %u times)", line, seen);
		return;
	}
	if (count < VGL_KEYS) {
		snprintf(s_vgl_keys[count].key, sizeof(s_vgl_keys[count].key), "%s", key);
		s_vgl_keys[count].count = 1;
		s_vgl_key_count++;
	}
	if (gl_tracing)
		gl_trace_printf("  [vgl] %s", line);
	log_printf("[vgl] %s", line);
}

/* vitaGL's start-up stages go to the loader's stage line. */
void je_vgl_stage(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	log_stage("%s", buf);
}

/* ------------------------------------------------------------------ */
/* For the profiler and the frame capture                              */
/* ------------------------------------------------------------------ */

const char *gl_fn_name(unsigned idx)
{
	return idx < GL_NUM_FUNCS ? gl_wraps[idx].name : "?";
}

/* The source a program's vertex or fragment shader was given, or NULL. */
const char *gl_program_source(GLuint prog, int fragment)
{
	if (prog >= MAX_NAMES)
		return NULL;
	unsigned shader = fragment ? s_prog_fs[prog] : s_prog_vs[prog];
	if (shader - 1 < MAX_NAMES - 1)
		return s_shader_src[shader];
	return NULL;
}

/* ------------------------------------------------------------------ */
/* [diag]: what the display shows (after the trace combo)              */
/* ------------------------------------------------------------------ */

/* FNV-1a over an 8 x 8 grid of pixels, to compare pictures in the log. */
static uint32_t diag_signature(const uint32_t *px, unsigned w, unsigned h, unsigned stride)
{
	uint32_t hash = 0x811c9dc5;
	for (unsigned gy = 0, y = h; gy < 8; gy++, y += 2 * h)
		for (unsigned gx = 0, x = w; gx < 8; gx++, x += 2 * w)
			hash = (px[(y >> 4) * stride + (x >> 4)] ^ hash) * 0x01000193;
	return hash;
}

/* A half size 24-bit BMP of an RGBA picture. */
static void diag_save_bmp(const char *path, const uint32_t *px, unsigned w, unsigned h, unsigned stride)
{
	unsigned bw = w >> 1, bh = h >> 1;
	unsigned row = ((bw + 1) * 3) & ~3u;
	unsigned image = row * bh, size = image + 54;
	uint8_t *bmp = calloc(1, size);
	if (!bmp)
		return;
	static const uint32_t layout[] = { 54, 40 };   /* pixel data offset, info header size */
	bmp[0] = 'B';
	bmp[1] = 'M';
	memcpy(bmp + 2, &size, 4);
	memcpy(bmp + 10, layout, 8);
	memcpy(bmp + 18, &bw, 4);
	memcpy(bmp + 22, &bh, 4);
	bmp[26] = 1;               /* planes */
	bmp[28] = 24;              /* bits per pixel */
	memcpy(bmp + 34, &image, 4);
	/* bottom-up rows, every other pixel, BGR */
	if (bw) {
		for (unsigned y = 0; y < bh; y++) {
			const uint8_t *src = (const uint8_t *)(px + 2 * y * stride);
			uint8_t *dst = bmp + 54 + (bh - 1 - y) * row;
			for (unsigned x = 0; x < bw; x++, src += 8, dst += 3) {
				dst[0] = src[2];
				dst[1] = src[1];
				dst[2] = src[0];
			}
		}
	}
	int err = plat_write_file(path, bmp, size);
	free(bmp);
	log_printf("[diag] saved %s (%ux%u)%s", path, bw, bh, err ? " FAILED" : "");
}

static unsigned display_stride(void)
{
	return (g_screen_w + 63) & ~63;
}

/* The display buffer on screen, as a BMP (unused in 0.1.20). */
void gl_diag_save_display(const char *name)
{
	char path[160];
	gt_sync_loader("[diag]");
	sceGxmFinish(gxm_context);
	snprintf(path, sizeof(path), DATA_PATH "/%s", name);
	diag_save_bmp(path, gxm_color_surfaces_addr[gxm_front_buffer_index % VGL_DISPLAY_BUFFERS],
	              g_screen_w, g_screen_h, display_stride());
}

static void gl_diag_frame(unsigned frame)
{
	char path[160];
	gt_sync_loader("[diag]");
	sceGxmFinish(gxm_context);
	SceDisplayFrameBuf now = { 0 }, next = { 0 };
	now.size = sizeof(now);
	next.size = sizeof(next);
	int now_err = sceDisplayGetFrameBuf(&now, SCE_DISPLAY_SETBUF_IMMEDIATE);
	int next_err = sceDisplayGetFrameBuf(&next, SCE_DISPLAY_SETBUF_NEXTFRAME);
	log_printf("[diag] frame %u: display shows %p (0x%x), next %p (0x%x) | last flip %p, %u flips, %u failed (last 0x%x) | front %u back %u",
	           frame, now.base, now_err, next.base, next_err, vgl_je_last_flip, vgl_je_flips, vgl_je_flip_fails,
	           vgl_je_flip_last_error, gxm_front_buffer_index, gxm_back_buffer_index);
	for (int i = 0; i < VGL_DISPLAY_BUFFERS; i++) {
		const uint32_t *px = gxm_color_surfaces_addr[i];
		if (!px)
			continue;
		void *data = sceGxmColorSurfaceGetData(&gxm_color_surfaces[i]);
		unsigned stride = display_stride();
		log_printf("[diag]   buffer %u at %p (surface data %p): centre 0x%08x, top left 0x%08x, signature 0x%08x",
		           i, px, data, px[stride * (g_screen_h / 2) + g_screen_w / 2], px[(stride + 1) * 8],
		           diag_signature(px, g_screen_w, g_screen_h, stride));
	}
	snprintf(path, sizeof(path), DATA_PATH "/shot_%u.bmp", frame);
	diag_save_bmp(path, gxm_color_surfaces_addr[gxm_front_buffer_index % VGL_DISPLAY_BUFFERS],
	              g_screen_w, g_screen_h, display_stride());

	/* Texture 2, which the game draws its menus into. */
	GLint bound = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
	glBindTexture(GL_TEXTURE_2D, 2);
	SceGxmTexture *tex = vglGetGxmTexture(GL_TEXTURE_2D);
	if (!tex || !sceGxmTextureGetData(tex)) {
		log_printf("[diag]   texture 2: none");
	} else {
		unsigned w = sceGxmTextureGetWidth(tex), h = sceGxmTextureGetHeight(tex);
		unsigned fmt = sceGxmTextureGetFormat(tex);
		const uint32_t *px = sceGxmTextureGetData(tex);
		unsigned stride = (w + 7) & ~7u;
		uint32_t centre = w && h ? px[(h >> 1) * stride + (w >> 1)] : 0;
		uint32_t sig = w > 15 && h > 15 ? diag_signature(px, w, h, stride) : 0;
		log_printf("[diag]   texture 2: %ux%u format 0x%08x at %p, centre 0x%08x, signature 0x%08x",
		           w, h, fmt, px, centre, sig);
		if (w - 64 <= 1984 && h - 64 <= 1984) {
			snprintf(path, sizeof(path), DATA_PATH "/tex2_%u.bmp", frame);
			diag_save_bmp(path, px, w, h, stride);
		}
	}
	glBindTexture(GL_TEXTURE_2D, bound);
}

/* ------------------------------------------------------------------ */
/* Once per presented frame                                            */
/* ------------------------------------------------------------------ */

/* Ends the frame trace, and starts one for frames 2, 3, 300 and 900 or
 * when L + R + d-pad down is pressed (then with a [diag] report). */
uint32_t gl_frame_number(void)
{
	return s_frame;
}

void gl_frame_end(void)
{
	g_io_activity++;
	vbgpu_frame();
	if (gl_tracing) {
		gt_sync_loader("trace");     /* the GL thread's lines of this frame ([emu], [vgl]) go in too */
		gl_trace_printf("==== end of frame %u%s ====", s_frame, s_trace_truncated ? " (trace truncated)" : "");
		if (s_trace_fd == -1) {
			plat_truncate(GLTRACE_PATH);
			s_trace_fd = plat_open_append(GLTRACE_PATH);
		}
		if (s_trace_fd != -1) {
			plat_write(s_trace_fd, s_trace_buf, s_trace_len);
			plat_sync(s_trace_fd);
		}
		s_trace_len = 0;
		gl_tracing = 0;
	}
	s_perf_frames++;
	s_frame++;
	if (!s_frames_started)
		s_frames_started = 1;
	if (s_diag_pending) {
		s_diag_pending = 0;
		gl_diag_frame(s_frame);
	}

	unsigned next = s_frame + 1;
	const char *why;
	if (plat_combo_pressed()) {
		s_diag_pending = 1;
		if (!s_trace_buf && !(s_trace_buf = malloc(TRACE_SIZE)))
			goto out;
		s_trace_len = 0;
		s_trace_truncated = 0;
		gl_tracing = 1;
		s_trace_all_values = 1;
		why = " (L + R + D-pad Down)";
	} else {

		if (s_trace_frames < 0)
			s_trace_frames = cfg_get_int("GLTraceFrames", 0) != 0;
		if (next > 3 && !(s_trace_frames && (next == 300 || next == 900)))
			goto out;
		if (!s_trace_buf && !(s_trace_buf = malloc(TRACE_SIZE)))
			goto out;
		s_trace_len = 0;
		s_trace_truncated = 0;
		gl_tracing = 1;
		s_trace_all_values = next == 900;
		why = "";
	}
	gl_trace_printf("==== frame %u (%.3f s)%s ====", next, (double)plat_time_us() / 1000000.0, why);
	log_printf("[gl] capturing frame %u into gltrace.txt", s_frame + 1);
out:
	gl_perf_tick();
}

/* ------------------------------------------------------------------ */
/* Start-up                                                            */
/* ------------------------------------------------------------------ */

/* The game's shaders pass these varyings; vitaGL binds them to TEXCOORD0..6. */
static const char *const s_asl_varyings[7] = {
	"aslgl_Texcoord0", "aslgl_Texcoord1", "aslgl_Texcoord2", "aslgl_Texcoord3",
	"aslgl_FrontColor", "aslgl_FrontSecondaryColor", "aslgl_FogFragCoord",
};

void gl_init_info(void)
{
	const GLubyte *version = glGetString(GL_VERSION);
	const GLubyte *renderer = glGetString(GL_RENDERER);
	log_printf("[gl] vitaGL: %s / %s", version, renderer);
	s_viewport[2] = s_scissor[2] = g_screen_w;
	s_viewport[3] = s_scissor[3] = g_screen_h;
	/* vitaGL.h declares the name as const GLchar *const *, but the
	 * function takes the string itself. */
	for (int i = 0; i < 7; i++)
		vglAddSemanticBinding((const GLchar *const *)s_asl_varyings[i], i, VGL_TYPE_TEXCOORD);
}

static GLuint selftest_shader(GLenum type, const char *src)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &src, NULL);
	glCompileShader(shader);
	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok)
		log_printf("[selftest] %s shader did not compile", type == GL_VERTEX_SHADER ? "vertex" : "fragment");
	return shader;
}

/* After vglInit: a clear and a triangle on the display, and a clear into
 * a framebuffer object, read back from memory. */
void gl_selftest(void)
{
	static const GLfloat tri[6] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f };
	log_printf("[selftest] ---- can the GPU draw where the display looks?");
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, g_screen_w, g_screen_h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	unsigned stride = display_stride();
	unsigned buf = gxm_back_buffer_index % VGL_DISPLAY_BUFFERS;
	const uint32_t *px = gxm_color_surfaces_addr[buf];
	log_printf("[selftest] window clear: buffer %u at %p (surface data %p): centre 0x%08x corner 0x%08x, want about 0xffbf8040",
	           buf, px, sceGxmColorSurfaceGetData(&gxm_color_surfaces[buf]),
	           px[stride * (g_screen_h / 2) + g_screen_w / 2], px[(stride + 1) * 5]);

	GLuint vs = selftest_shader(GL_VERTEX_SHADER,
		"attribute vec2 pos;\nvoid main() { gl_Position = vec4(pos, 0.0, 1.0); }\n");
	GLuint fs = selftest_shader(GL_FRAGMENT_SHADER,
		"precision mediump float;\nuniform vec4 col;\nvoid main() { gl_FragColor = col; }\n");
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glLinkProgram(prog);
	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		log_printf("[selftest] window triangle skipped: the test program did not link");
	} else {
		glUseProgram(prog);
		glUniform4f(glGetUniformLocation(prog, "col"), 1.0f, 0.0f, 1.0f, 1.0f);
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
		glEnableVertexAttribArray(0);
		glDisable(GL_BLEND);
		glDisable(GL_DEPTH_TEST);
		glDisable(GL_CULL_FACE);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
		px = gxm_color_surfaces_addr[gxm_back_buffer_index % VGL_DISPLAY_BUFFERS];
		log_printf("[selftest] window triangle: centre 0x%08x, want 0xffff00ff; corner 0x%08x, want the clear colour",
		           px[stride * (g_screen_h / 2) + g_screen_w / 2], px[(stride + 1) * 5]);
		glDisableVertexAttribArray(0);
		glUseProgram(0);
	}
	glDeleteProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);

	GLuint tex = 0, fb = 0;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glViewport(0, 0, 64, 64);
	glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();
	const uint32_t *data = vglGetTexDataPointer(GL_TEXTURE_2D);
	log_printf("[selftest] framebuffer object clear: texture data %p: 0x%08x, want 0xff00ff00",
	           data, data ? data[32 * 64 + 32] : 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, g_screen_w, g_screen_h);
	glFinish();
	glDeleteFramebuffers(1, &fb);
	glBindTexture(GL_TEXTURE_2D, 0);
	glDeleteTextures(1, &tex);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	for (int i = 16; i && glGetError(); i--)
		;
	log_printf("[selftest] ---- done");
}

/* ------------------------------------------------------------------ */
/* gl_get_proc_address                                                 */
/* ------------------------------------------------------------------ */

/* Names are also looked up without these vendor suffixes. */
static const char *const s_vendor_suffixes[8] = { "OES", "EXT", "ARB", "APPLE", "ATI", "NV", "KHR", "IMG" };

/* The loader's own GL functions, found before vitaGL's. */
typedef struct {
	const char *name;
	void *fn;
} gl_override_t;

static const gl_override_t s_overrides[] = {
	{ "glGetString", (void *)glo_glGetString },
	{ "glShaderSource", (void *)glo_glShaderSource },
	{ "glCompileShader", (void *)glo_glCompileShader },
	{ "glLinkProgram", (void *)glo_glLinkProgram },
	{ "glDeleteProgram", (void *)glo_glDeleteProgram },
	{ "glDeleteShader", (void *)glo_glDeleteShader },
	{ "glCreateShader", (void *)glo_glCreateShader },
	{ "glAttachShader", (void *)glo_glAttachShader },
	{ "glGetUniformLocation", (void *)glo_glGetUniformLocation },
	{ "glUniform1i", (void *)glo_glUniform1i },
	{ "glUniform1iv", (void *)glo_glUniform1iv },
	{ "glUniform1f", (void *)glo_glUniform1f },
	{ "glUniform4f", (void *)glo_glUniform4f },
	{ "glUniform1fv", (void *)glo_glUniform1fv },
	{ "glUniform2fv", (void *)glo_glUniform2fv },
	{ "glUniform3fv", (void *)glo_glUniform3fv },
	{ "glUniform4fv", (void *)glo_glUniform4fv },
	{ "glUniformMatrix2fv", (void *)glo_glUniformMatrix2fv },
	{ "glUniformMatrix3fv", (void *)glo_glUniformMatrix3fv },
	{ "glUniformMatrix4fv", (void *)glo_glUniformMatrix4fv },
	{ "glUseProgram", (void *)glo_glUseProgram },
	{ "glDrawElements", (void *)glo_glDrawElements },
	{ "glDrawArrays", (void *)glo_glDrawArrays },
	{ "glGetIntegerv", (void *)glo_glGetIntegerv },
	{ "glGetFloatv", (void *)glo_glGetFloatv },
	{ "glGetError", (void *)glo_glGetError },
	{ "glCheckFramebufferStatus", (void *)glo_glCheckFramebufferStatus },
	{ "glEnable", (void *)glo_glEnable },
	{ "glDisable", (void *)glo_glDisable },
	{ "glIsEnabled", (void *)glo_glIsEnabled },
	{ "glScissor", (void *)glo_glScissor },
	{ "glViewport", (void *)glo_glViewport },
	{ "glClear", (void *)glo_glClear },
	{ "glBindRenderbuffer", (void *)glo_glBindRenderbuffer },
	{ "glRenderbufferStorage", (void *)glo_glRenderbufferStorage },
	{ "glRenderbufferStorageMultisample", (void *)glo_glRenderbufferStorageMultisample },
	{ "glFramebufferRenderbuffer", (void *)glo_glFramebufferRenderbuffer },
	{ "glFramebufferTexture2D", (void *)glo_glFramebufferTexture2D },
	{ "glDeleteRenderbuffers", (void *)glo_glDeleteRenderbuffers },
	{ "glGetRenderbufferParameteriv", (void *)glo_glGetRenderbufferParameteriv },
	{ "glPixelStorei", (void *)glo_glPixelStorei },
	{ "glTexImage2D", (void *)glo_glTexImage2D },
	{ "glTexSubImage2D", (void *)glo_glTexSubImage2D },
	{ "glCompressedTexImage2D", (void *)glo_glCompressedTexImage2D },
	{ "glCopyTexImage2D", (void *)glo_glCopyTexImage2D },
	{ "glCopyTexSubImage2D", (void *)glo_glCopyTexSubImage2D },
	{ "glReadPixels", (void *)glo_glReadPixels },
	{ "glBindFramebuffer", (void *)glo_glBindFramebuffer },
	{ "glBlendFunc", (void *)glo_glBlendFunc },
	{ "glBlendFuncSeparate", (void *)glo_glBlendFuncSeparate },
	{ "glBlendColor", (void *)glo_glBlendColor },
	{ "glDetachShader", (void *)glo_glDetachShader },
	{ "glGetShaderPrecisionFormat", (void *)glo_glGetShaderPrecisionFormat },
	{ "glIsBuffer", (void *)glo_glIsBuffer },
	{ "glIsShader", (void *)glo_glIsShader },
	{ "glGetUniformfv", (void *)glo_glGetUniformfv },
	{ "glGetUniformiv", (void *)glo_glGetUniformiv },
	{ "glGetTexParameteriv", (void *)glo_glGetTexParameteriv },
	{ "glGetTexParameterfv", (void *)glo_glGetTexParameterfv },
	{ "glCompressedTexSubImage2D", (void *)glo_glCompressedTexSubImage2D },
	{ "glValidateProgram", (void *)glo_glValidateProgram },
	{ "glSampleCoverage", (void *)glo_glSampleCoverage },
	{ "glTexParameterfv", (void *)glo_glTexParameterfv },
	{ "glFenceSync", (void *)glo_glFenceSync },
	{ "glClientWaitSync", (void *)glo_glClientWaitSync },
	{ "glWaitSync", (void *)glo_glWaitSync },
	{ "glDeleteSync", (void *)glo_glDeleteSync },
	{ "glDrawBuffers", (void *)glo_glDrawBuffers },
	{ "glGetBufferPointerv", (void *)glo_glGetBufferPointerv },
	{ "glBufferParameteri", (void *)glo_glBufferParameteri },
	{ "glFlushMappedBufferRange", (void *)glo_glFlushMappedBufferRange },
};
#define NUM_OVERRIDES ((int)(sizeof(s_overrides) / sizeof(s_overrides[0])))
/* 69 in the v0.1.20 binary; v0.1.28 adds glBlendFunc and glBlendFuncSeparate (guicache.c). */
_Static_assert(NUM_OVERRIDES == 71, "the GL replacement table has 71 entries");

static void *override_find(const char *name)
{
	for (int i = 0; i < NUM_OVERRIDES; i++)
		if (!strcmp(s_overrides[i].name, name))
			return s_overrides[i].fn;
	return NULL;
}

/* The function behind a GL name: the loader's version or vitaGL's (the GL
 * thread reads state with these). */
void *gl_real_fn(const char *name)
{
	void *fn = override_find(name);
	return fn ? fn : vglGetProcAddress(name);
}

/* The GL thread can run: the HUD copy (GuiEvery 2 or 3) binds framebuffers
 * and reads state on the game thread in ways the GL thread does not follow. */
int gl_threadable(void)
{
	if (guicache_every() > 1) {
		log_printf("[glthread] off: GuiEvery=%d (the HUD copy) does not work with the GL thread", guicache_every());
		return 0;
	}
	return 1;
}

void *gl_get_proc_address(const char *name)
{
	if (!name)
		return NULL;
	const char *base = name;
	char stripped[96];
	size_t len = strlen(name);
	for (int i = 0; i < 8; i++) {
		size_t slen = strlen(s_vendor_suffixes[i]);
		if (len > slen && !strcmp(name + len - slen, s_vendor_suffixes[i])) {
			snprintf(stripped, sizeof(stripped), "%.*s", (int)(len - slen), name);
			base = stripped;
			break;
		}
	}

	void *fn = override_find(name);
	if (!fn)
		fn = override_find(base);
	if (!fn) {
		fn = vglGetProcAddress(name);
		if (!fn && base != name)
			fn = vglGetProcAddress(base);
		if (!fn) {
			fn = so_unresolved_thunk(name);
			log_printf("[gl] %s is not provided by vitaGL -> stub", name);
			return fn;
		}
	}
	for (int i = 0; i < GL_NUM_FUNCS; i++) {
		if (strcmp(gl_wraps[i].name, base))
			continue;
		void **real = gl_wraps[i].real;
		if (*real && *real != fn) {
			if (gt_cfg)
				log_printf("[glthread] %s goes to the game without a wrapper: the GL thread does not see its calls", name);
			return fn;
		}
		*real = fn;
		return gl_wraps[i].wrapper;
	}
	return fn;
}
