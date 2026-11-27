#ifndef JE_GL_INTERNAL_H
#define JE_GL_INTERNAL_H

/* Shared between gl_glue.c and gl_glsl.c (the GLSL rewriting). */

#include <stddef.h>
#include <stdint.h>

#define VSC_BLOCK      200     /* vs_c[200] */
#define VSC_MAX_READ   160     /* more than this and the shader keeps the whole block */

typedef struct {
	int count;                 /* constants the shader reads */
	uint8_t reg[VSC_BLOCK];    /* compacted slot -> vs_c index */
} vsc_map_t;                   /* 204 bytes, kept per shader and per program */

/* A growing string: always NUL terminated once something was appended. */
typedef struct {
	char *p;
	size_t len;
	size_t cap;
} strbuf_t;

char *glsl_translate(const char *src, int is_vertex);

char *glsl_compact_constants(const char *src, uint8_t reg[VSC_BLOCK], int *count);

#endif
