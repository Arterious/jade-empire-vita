#ifndef JE_GL_GLUE_H
#define JE_GL_GLUE_H

#include <stdint.h>

#define GL_NUM_FUNCS 359

typedef struct {
	const char *name;
	void **real;          /* where the wrapper finds the function it calls */
	void *wrapper;
} gl_wrap_t;
extern const gl_wrap_t gl_wraps[GL_NUM_FUNCS];   /* gl_wrap.c, in vitaGL.h order */

void *gl_get_proc_address(const char *name);
const char *gl_fn_name(unsigned idx);         /* "?" when out of range */
extern uint32_t gl_calls[GL_NUM_FUNCS];       /* calls per function */
extern int gl_tracing;                        /* a frame trace is being written */
void gl_trace_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void gl_trace_values(const float *v, int n);  /* uniform values under the call */

void gl_init_info(void);      /* after vglInit: versions, attribute names */
void gl_selftest(void);       /* can the GPU draw where the display looks? */
void gl_frame_end(void);      /* once per presented frame */
uint32_t gl_frame_number(void); /* frames presented so far */

/* For the GL thread (glthread.c). */
void *gl_real_fn(const char *name);           /* the function a wrapper calls (loader's or vitaGL's) */
int gl_threadable(void);                      /* 0 when a setting rules the GL thread out */
int gl_pixel_size(unsigned format, unsigned type);   /* bytes per pixel of an upload; 0 unknown */

int gl_vsc_regs(int loc, const uint8_t **regs);
void gl_vsc_upload_packed(int loc, int count, const float *vals);

/* Present in 0.1.20 but called by nothing (the capture used the first). */
const char *gl_program_source(unsigned int prog, int fragment);
void gl_perf_poll(void);
void gl_diag_save_display(const char *name);

#endif
