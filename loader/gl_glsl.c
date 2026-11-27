#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gl_internal.h"

static void sb_append(strbuf_t *sb, const char *s, size_t n)
{
	size_t need = sb->len + n + 1;
	if (sb->cap < need) {
		/* 1 KB to start with, then doubled */
		size_t cap = sb->cap ? sb->cap : 0x200;
		do
			cap *= 2;
		while (cap < need);
		char *p = realloc(sb->p, cap);
		if (!p)
			return;
		sb->p = p;
		sb->cap = cap;
	}
	memcpy(sb->p + sb->len, s, n);
	sb->len += n;
	sb->p[sb->len] = '\0';
}

static int is_ident_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* The first whole-word `word` in [start, end), or NULL. */
static const char *find_word(const char *start, const char *end, const char *word)
{
	size_t n = strlen(word);
	for (const char *p = start; p + n <= end; p++) {
		if (memcmp(p, word, n))
			continue;
		if (p > start && is_ident_char(p[-1]))
			continue;
		if (p + n < end && is_ident_char(p[n]))
			continue;
		return p;
	}
	return NULL;
}

/* The zero of a float type, NULL for other types. */
static const char *zero_of(const char *type)
{
	if (!strcmp(type, "float"))
		return "0.0";
	if (!strcmp(type, "vec2"))
		return "vec2(0.0)";
	if (!strcmp(type, "vec3"))
		return "vec3(0.0)";
	if (!strcmp(type, "vec4"))
		return "vec4(0.0)";
	return NULL;
}

#define MAX_OUTPUTS 24     /* gl_Position or gl_FragColor, and up to 23 varyings */

typedef struct {
	char name[64];
	char type[16];
} glsl_output_t;

/* "gl_Position" -> "Position": the temporaries are je_<this>. */
static const char *bare_name(const char *name)
{
	return name[0] == 'g' && name[1] == 'l' && name[2] == '_' ? name + 3 : name;
}

char *glsl_translate(const char *src, int is_vertex)
{
	if (!src || !strstr(src, "aslFogEmu"))
		return NULL;
	const char *main_fn = strstr(src, "void main(");
	if (!main_fn || strstr(main_fn + 1, "void main("))
		return NULL;
	const char *open = strchr(main_fn, '{');
	if (!open || !*open)
		return NULL;
	/* main's closing brace */
	const char *close = open;
	for (int depth = 0; ; ) {
		if (*close == '{')
			depth++;
		else if (*close == '}' && --depth == 0)
			break;
		if (!*++close)
			return NULL;
	}
	const char *body = open + 1;
	/* An early return would skip the writes at the end. */
	if (find_word(body, close, "return") || strstr(src, "gl_FragData"))
		return NULL;

	glsl_output_t out[MAX_OUTPUTS];
	int count;
	if (!is_vertex) {
		if (!find_word(body, close, "gl_FragColor"))
			return NULL;
		strcpy(out[0].name, "gl_FragColor");
		strcpy(out[0].type, "vec4");
		count = 1;
	} else {
		if (!find_word(body, close, "gl_Position"))
			return NULL;
		strcpy(out[0].name, "gl_Position");
		strcpy(out[0].type, "vec4");
		/* the varyings declared before main */
		int n = 0;
		if (src < main_fn) {
			const char *line = src;
			do {
				const char *eol = strchr(line, '\n');
				if (!eol)
					eol = line + strlen(line);
				if (!strncmp(line, "varying ", 8)) {
					char a[64], b[64], c[64], name[64];
					memset(a, 0, sizeof(a));
					memset(b, 0, sizeof(b));
					memset(c, 0, sizeof(c));
					const char *type = a, *var = b;
					if (sscanf(line + 8, "%63s %63s %63s", a, b, c) > 2 &&
					    (!strcmp(a, "lowp") || !strcmp(a, "mediump") || !strcmp(a, "highp"))) {
						type = b;
						var = c;
					}
					snprintf(name, sizeof(name), "%s", var);
					char *semi = strchr(name, ';');
					if (semi)
						*semi = '\0';
					if (name[0] && !strchr(name, '[') && strlen(type) < 16) {
						snprintf(out[1 + n].name, sizeof(out[1 + n].name), "%s", name);
						snprintf(out[1 + n].type, sizeof(out[1 + n].type), "%.15s", type);
						n++;
					}
				}
				line = *eol ? eol + 1 : eol;
			} while (n != MAX_OUTPUTS - 1 && line < main_fn);
		}
		count = n + 1;
	}

	/* Every output must be a float type, declared at most once before
	 * main (a varying's own declaration) and unused after it. */
	for (int i = 0; i < count; i++) {
		if (!zero_of(out[i].type))
			return NULL;
		int seen = 0;
		const char *p = src, *hit;
		while ((hit = find_word(p, main_fn, out[i].name))) {
			seen++;
			p = hit + strlen(out[i].name);
		}
		if (seen > (i == 0 ? 0 : (is_vertex ? 1 : 0)))
			return NULL;
		if (find_word(close, close + strlen(close), out[i].name))
			return NULL;
	}

	strbuf_t sb = { 0 };
	char tmp[512];
	sb_append(&sb, src, main_fn - src);
	sb_append(&sb, main_fn, body - main_fn);
	sb_append(&sb, "\n", 1);
	for (int i = 0; i < count; i++) {
		snprintf(tmp, 160, "%s je_%s = %s;\n", out[i].type, bare_name(out[i].name), zero_of(out[i].type));
		sb_append(&sb, tmp, strlen(tmp));
	}
	/* the body, with the outputs renamed */
	const char *p = body;
	while (p < close) {
		const char *first = NULL;
		int which = -1;
		for (int i = 0; i < count; i++) {
			const char *hit = find_word(p, close, out[i].name);
			if (hit && (!first || hit < first)) {
				first = hit;
				which = i;
			}
		}
		if (!first) {
			sb_append(&sb, p, close - p);
			break;
		}
		sb_append(&sb, p, first - p);
		sb_append(&sb, "je_", 3);
		const char *bare = bare_name(out[which].name);
		sb_append(&sb, bare, strlen(bare));
		p = first + strlen(out[which].name);
	}
	sb_append(&sb, "\n", 1);
	for (int i = 0; i < count; i++) {
		snprintf(tmp, sizeof(tmp), "%s = je_%s;\n", out[i].name, bare_name(out[i].name));
		sb_append(&sb, tmp, strlen(tmp));
	}
	sb_append(&sb, close, strlen(close));
	return sb.p;
}

char *glsl_compact_constants(const char *src, uint8_t reg[VSC_BLOCK], int *count)
{
	static const char decl_text[] = "uniform vec4 vs_c[200];";
	*count = 0;
	if (!src)
		return NULL;
	/* one declaration, at the start of a line */
	const char *decl = strstr(src, decl_text);
	if (!decl || (decl != src && decl[-1] != '\n') || strstr(decl + 1, decl_text))
		return NULL;
	const char *decl_name = decl + 13;           /* its "vs_c" */
	const char *decl_end = decl + 22;            /* past "vs_c[200]" */
	const char *end = src + strlen(src);

	/* Which constants are read: every other use must be vs_c[<number>]. */
	uint8_t used[VSC_BLOCK];
	memset(used, 0, sizeof(used));
	for (const char *p = src; (p = find_word(p, end, "vs_c")); p += 4) {
		if (p == decl_name)
			continue;
		if (p[4] != '[' || (unsigned char)(p[5] - '0') > 9)
			return NULL;
		const char *q = p + 5;
		int idx = 0;
		do {
			idx = idx * 10 + (*q - '0');
			if (idx >= VSC_BLOCK)
				return NULL;
			q++;
		} while ((unsigned char)(*q - '0') <= 9);
		if (*q != ']')
			return NULL;
		used[idx] = 1;
	}
	uint8_t slot[VSC_BLOCK];
	int n = 0;
	for (int i = 0; i < VSC_BLOCK; i++) {
		if (used[i]) {
			reg[n] = i;
			slot[i] = n;
			n++;
		}
	}
	if (n == 0 || n > VSC_MAX_READ)
		return NULL;

	strbuf_t sb = { 0 };
	const char *p = src, *hit;
	while ((hit = find_word(p, end, "vs_c"))) {
		char name[32];
		sb_append(&sb, p, hit - p);
		if (hit == decl_name) {
			p = decl_end;
			snprintf(name, sizeof(name), "vs_c[%d]", n);
		} else {
			const char *q = hit + 5;
			int idx = 0;
			while ((unsigned char)(*q - '0') <= 9)
				idx = idx * 10 + (*q++ - '0');
			p = q + 1;
			snprintf(name, sizeof(name), "vs_c[%d]", slot[idx]);
		}
		sb_append(&sb, name, strlen(name));
	}
	sb_append(&sb, p, strlen(p));
	if (!sb.p)
		return NULL;
	*count = n;
	return sb.p;
}
