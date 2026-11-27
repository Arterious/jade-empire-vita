#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "vbgpu.c"

/* ---- fakes ---- */
static uint32_t frame_no; uint32_t gl_frame_number(void) { return frame_no; }
int plat_thread_id(void) { return (int)syscall(SYS_gettid); }
void plat_sleep_us(uint32_t us) { usleep(us); }
typedef struct { void (*f)(void *); void *a; } ts_t;
static void *tr(void *p) { ts_t t = *(ts_t *)p; free(p); t.f(t.a); return NULL; }
int plat_thread_start(const char *n, void (*e)(void *), void *a, uint32_t s, int h) { (void)n;(void)s;(void)h; pthread_t th; ts_t *t = malloc(sizeof *t); t->f = e; t->a = a; return pthread_create(&th, NULL, tr, t); }
int cfg_get_int(const char *k, int d) { (void)k; return d; }
static size_t vram_free = 64 << 20; size_t vglMemFree(vglMemType t) { (void)t; return vram_free; }
/* GL buffers: malloc'd copies; names are pointers like vitaGL */
typedef struct { void *ptr; uint32_t size; int alive; } fbuf_t;
static int live_bufs, deleted_bufs, bound_now; static GLuint bound;
static fbuf_t fb[200000]; static GLuint fb_next = 1;
#define FB(id) (&fb[id])
GLuint vgl_je_static_buffer(const void *data, uint32_t size, void **gpu) {
	GLuint id = fb_next++; fbuf_t *b = FB(id); b->ptr = malloc(size); if (data) memcpy(b->ptr, data, size); b->size = size; b->alive = 1;
	live_bufs++; *gpu = b->ptr; return id; }
void glBindBuffer(GLenum t, GLuint b) { (void)t; bound = b; }
void glDeleteBuffers(int n, const GLuint *ids) { for (int i = 0; i < n; i++) { fbuf_t *b = FB(ids[i]);
	if (!b->alive) { printf("DOUBLE DELETE\n"); exit(1); } if (bound == ids[i]) { printf("DELETED WHILE BOUND\n"); exit(1); }
	b->alive = 0; live_bufs--; deleted_bufs++; } }
/* This harness exercises the direct renderer. */
int gt_active(void) { return 0; }
void gt_sync_loader(const char *reason) { (void)reason; }
void gt_unbind_array_buffer(uint32_t id) {
	if (bound == id) glBindBuffer(GL_ARRAY_BUFFER, 0);
}
void gt_delete_buffer(uint32_t id) { glDeleteBuffers(1, &id); }
/* the game's functions */
static const uint16_t start_code[4] = { 0x6ec1, 0x2900, 0xbf0c, 0x6b80 };
static int game_lock(void *vb, unsigned off, unsigned size, void **out, unsigned long fl) { (void)size;(void)fl;
	uint8_t *o = vb; if (U32(o, VB_GLBUF) != 0) { printf("LOCK SAW A GL BUFFER\n"); exit(1); }
	*out = PTR(o, VB_DATA) + off; U32(o, VB_LOCKS)++; return 0; }
static int game_lock_t44(void *vb9, unsigned off, unsigned size, void **out, unsigned long fl) { return game_lock((uint8_t *)vb9 - 44, off, size, out, fl); }
static void *game_dtor(void *vb) { uint8_t *o = vb; if (U32(o, VB_GLBUF) != 0) { printf("DTOR SAW A GL BUFFER\n"); exit(1); } free(PTR(o, VB_DATA)); return vb; }
static uint8_t device[0x3000];
static int game_ss(void *dev, unsigned st, void *vb9, unsigned off, unsigned stride) { (void)off;(void)stride; *(uint8_t **)((uint8_t *)dev + DEV_STREAMS + 4 * st) = vb9 ? (uint8_t *)vb9 - 44 : NULL; return 0; }
static int game_ss_t12(void *dev12, unsigned st, void *vb9, unsigned off, unsigned stride) { return game_ss((uint8_t *)dev12 - 12, st, vb9, off, stride); }
void *so_symbol(so_module_t *m, const char *name) { (void)m;
	if (strstr(name, "Thn44") && strstr(name, "Lock")) return (void *)game_lock_t44;
	if (strstr(name, "Lock")) return (void *)game_lock;
	if (strstr(name, "MacD1Ev")) return (void *)game_dtor;
	if (strstr(name, "Thn12")) return (void *)game_ss_t12;
	if (strstr(name, "SetStreamSource")) return (void *)game_ss;
	if (strstr(name, "ASLGetBufferStartOffset")) return (void *)start_code;
	return NULL; }
int so_patch_import(so_module_t *m, const char *n, void *f) { (void)m;(void)n;(void)f; return 1; }
int so_patch_pointers(so_module_t *m, const char *n, void *f) { (void)m;(void)n;(void)f; return 1; }

/* ---- the game's buffers ---- */
#define NB 300
static uint8_t *objs[NB];
static uint8_t *mk(uint32_t size) { uint8_t *o = calloc(1, 0x80); PTR(o, VB_DEVICE) = device; U32(o, VB_SIZE) = size;
	PTR(o, VB_DATA) = malloc(size); for (uint32_t i = 0; i < size; i++) PTR(o, VB_DATA)[i] = (uint8_t)(i * 7 + size); return o; }
/* the game's draw: what MacEnableArrays binds */
static uint64_t drawn_from_gl, drawn_plain; static uint8_t *sneaky_obj; static int stale_sneaky; static uint32_t last_stale;
static void draw(uint8_t *o) {
	uint32_t id = U32(o, VB_GLBUF);
	if (id != U32(device, DEV_ARRAY_BUF)) { glBindBuffer(GL_ARRAY_BUFFER, id); U32(device, DEV_ARRAY_BUF) = id; }
	if (id) { fbuf_t *b = FB(id); if (!b->alive) { printf("DRAW FROM A DELETED BUFFER\n"); exit(1); }
		if (memcmp(b->ptr, PTR(o, VB_DATA), b->size)) { if (o == sneaky_obj) { stale_sneaky++; last_stale = frame_no; } else { printf("STALE DATA DRAWN (frame %u)\n", frame_no); exit(1); } } drawn_from_gl++; }
	else drawn_plain++; }

int main(void) {
	so_module_t core;
	vbgpu_install(&core);
	uint64_t seed = 1234;
	for (int i = 0; i < NB; i++) objs[i] = mk(256 + (i * 977) % 200000);
	int sneaky = 17;      /* this one gets written without a Lock once */
	for (frame_no = 1; frame_no < 3000; frame_no++) {
		for (int k = 0; k < 120; k++) {
			seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
			int i = (int)(seed % NB);
			uint8_t *o = objs[i];
			int act = (int)((seed >> 20) % 100);
			if (act < 3 && i % 5 == 0) {          /* dynamic ones get locked and written */
				void *p; hook_lock_t44(o + 44, 0, 0, &p, 0); memset(p, (int)frame_no, 16); U32(o, VB_LOCKS)--;
			} else if (act < 4 && frame_no % 7 == 0) { /* destroyed and made again */
				hook_dtor(o); free(o); objs[i] = mk(256 + (unsigned)(seed % 150000));
			} else {
				if (act & 1) hook_set_stream(device, 0, o + 44, 0, 16); else hook_set_stream_t12(device + 12, 0, o + 44, 0, 16);
				draw(o);
			}
		}
		if (frame_no == 1500) { sneaky_obj = objs[sneaky]; vbe_t *e = vb_find(sneaky_obj); printf("sneaky buffer before: state %d (2 = on the GPU)\n", e ? e->state : -1); PTR(objs[sneaky], VB_DATA)[5] ^= 0xff; }   /* changed without a lock */
		vbgpu_frame();
		if (frame_no >= 1500 && frame_no < 1800) usleep(10000);      /* let the check find it */
		if (frame_no == 1800) { int i = sneaky; uint8_t *o = objs[i]; vbe_t *e = vb_find(o);
			printf("sneaky buffer: state %d (4 = never), dirty %d\n", e ? e->state : -1, e ? e->dirty : -1); 
			/* from now on draws of it must be from plain memory */ }
	}
	char line[1024]; line[0] = 0; vbgpu_report(line, sizeof line);
	printf("stale draws of the changed buffer: %d (last at frame %u)\n", stale_sneaky, last_stale);
	printf("%s\nlive GL buffers %d, deleted %d, drawn from GL %llu, plain %llu, uploaded now %u (%u KB), table %u\n", line,
	       live_bufs, deleted_bufs, (unsigned long long)drawn_from_gl, (unsigned long long)drawn_plain, vb_now, vb_bytes >> 10, vb_count);
	return 0;
}
