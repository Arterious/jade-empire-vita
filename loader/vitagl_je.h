#ifndef JE_VITAGL_JE_H
#define JE_VITAGL_JE_H

#include <stdint.h>
#include <vitaGL.h>
#include <psp2/gxm.h>

/* ---- Hooks the loader provides and vitaGL-je calls (gl_glue.c) ---- */

/* vitaGL's log lines ("source/gxm.c:816 JE display scene ...") become
 * "[vgl] ..." lines of the loader log, rate limited per source line. */
void je_vgl_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* 0x81019f8c */
/* The "[stage] ..." marks of vglInit and init_gxm (log_stage). */
void je_vgl_stage(const char *fmt, ...) __attribute__((format(printf, 1, 2))); /* 0x8101a110 */

/* ---- vitaGL-je additions ---- */

/* What a GL call is doing inside vitaGL (VGL_JE_ST_*: index scan, vertex
 * copy...). The loader's GL wrappers clear it, its profiler samples it. */
extern volatile uint8_t vgl_je_stage;                                   /* 0x814d1500 */

/* Size of what draws go to: the bound framebuffer's, or the display's. */
void vglJeWriteTargetSize(int *w, int *h);                              /* 0x8110e8f8 */
/* The compiled GXM programs of a linked program (NULL when there is none). */
void vglJeProgramGxp(GLuint prog, const SceGxmProgram **vp, const SceGxmProgram **fp); /* 0x8110e928 */
/* Size and GXM format of a texture; 0 when it has no storage (gamepatch). */
int vglJeTextureInfo(GLuint tex, uint32_t *w, uint32_t *h, uint32_t *fmt); /* 0x8110ebd0 */
extern int vgl_je_tex_levels;                                           /* 0x8160a3e8 (gamepatch) */

/* Buffer object counters ([perf] buffers line). */
extern uint32_t vgl_je_bufdata_calls;          /* 0x8145c1f0: glBufferData calls */
extern uint64_t vgl_je_bufdata_bytes;          /* 0x8145c1f8 */
extern uint32_t vgl_je_buf_alloc_fails;        /* 0x8145c200 */
extern uint64_t vgl_je_bufsub_bytes;           /* 0x8145c208: glBufferSubData bytes */
extern uint32_t vgl_je_bufsub_appended;        /* 0x8145c210 */
extern uint32_t vgl_je_bufsub_copied;          /* 0x8145c214 */
extern uint64_t vgl_je_bufsub_copied_bytes;    /* 0x8145c218 */
extern uint32_t vgl_je_bufsub_in_place;        /* 0x8145c220 */

/* Client vertex array counters ([perf] client vertex arrays line). */
extern uint64_t vgl_je_cva_borrowed_bytes;     /* 0x8145c340: read from another attribute's copy */
extern uint64_t vgl_je_cva_copied_bytes;       /* 0x8145c348 */
extern uint32_t vgl_je_cva_scanned_client;     /* 0x8145c3c8: index scans of client memory */
extern uint64_t vgl_je_cva_scanned_indices;    /* 0x8145c3d0 */
extern uint32_t vgl_je_cva_max_remembered;     /* 0x8145c3d8: highest index taken from the cache */
extern uint32_t vgl_je_cva_checks;             /* 0x8145c3e0: cache entries verified by a full scan */
extern uint32_t vgl_je_cva_wrong;              /* 0x8145c3e4: ... that were wrong */
extern uint32_t vgl_je_cva_scanned_buffer;     /* 0x8145c3e8: index scans of buffer objects */

extern uint64_t vgl_je_cva_below_low_bytes, vgl_je_cva_repeat_bytes, vgl_je_cva_samefr_bytes;
/* v0.1.28: indexed draws copy client vertex data from the lowest index used
 * (VertexCopyRange); a GLboolean in vitaGL. */
extern unsigned char vgl_je_range_copy;

extern unsigned char vgl_je_vcache_on;
extern uint64_t vgl_je_cva_vc_hit_bytes, vgl_je_cva_vc_new_bytes, vgl_je_cva_vc_full;

extern void *(*vgl_je_shader_cache_get)(const char *fname, uint32_t *size);

/* v0.1.33 (vbgpu.c): a GL buffer in GPU memory with `size` bytes of `data`. */
GLuint vgl_je_static_buffer(const void *data, uint32_t size, void **gpu_data);

void vgl_je_draw_hint(GLboolean on, uint32_t low, uint32_t top);
extern uint32_t vgl_je_stat_hint_used, vgl_je_stat_hint_checks, vgl_je_stat_hint_wrong;
uint32_t vgl_je_attrib_offset_swap(GLuint index, uint32_t offset);
uint32_t vgl_je_program_attr_mask(GLuint prog);
/* v0.1.36: the size the last glVertexAttrib* gave an attribute (vitaGL's
 * vertex_attrib_size, its size while its array is off). */
GLint vgl_je_attrib_cur_size(GLuint index);

/* Display counters ([perf] display and [diag] lines). */
extern uint32_t vgl_je_flips;                  /* 0x814e576c */
extern void *vgl_je_last_flip;                 /* 0x814e5770: address of the last buffer flipped to */
extern uint32_t vgl_je_flip_fails;             /* 0x814e5774 */
extern uint32_t vgl_je_flip_last_error;        /* 0x814e5778 */
extern uint32_t vgl_je_rt_reused;              /* 0x814e5980: render target pool */
extern uint32_t vgl_je_rt_new;                 /* 0x814e5984 */
extern uint32_t vgl_je_gc_overflows;           /* 0x814e5988 */
extern uint32_t vgl_je_depth_reused;           /* 0x814e5d14: depth-stencil buffer pool */
extern uint32_t vgl_je_depth_new;              /* 0x814e5d18 */
extern uint32_t vgl_je_swaps;                  /* 0x814e5d74 */
extern uint32_t vgl_je_splash_dropped;         /* 0x814e5d8c: swaps dropped during the splash */

/* ---- Stock vitaGL internals that vitaGL.h does not declare (gxm.c) ---- */

#define VGL_DISPLAY_MAX_BUFFERS 5    /* DISPLAY_MAX_BUFFER_COUNT */
#define VGL_DISPLAY_BUFFERS     3    /* gxm_display_buffer_count's default, which the loader assumes */

extern void *gxm_color_surfaces_addr[VGL_DISPLAY_MAX_BUFFERS];             /* 0x814e5bf8 */
extern SceGxmColorSurface gxm_color_surfaces[VGL_DISPLAY_MAX_BUFFERS];     /* 0x814e5c0c */
extern SceGxmContext *gxm_context;                                         /* 0x814e5d4c */
extern unsigned int gxm_back_buffer_index;                                 /* 0x814e5d5c */
extern unsigned int gxm_front_buffer_index;                                /* 0x814e5d64 */

#endif
