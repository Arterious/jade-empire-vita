#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vitaGL.h>

#include "gl_glue.h"
#include "glthread.h"
#include "log.h"
#include "plat.h"
#include "so_util.h"
#include "usercfg.h"
#include "vbgpu.h"

/* IDirect3DVertexBuffer_Mac (libJadeEmpireCore, Aspyr 1.0.0) */
#define VB_DEVICE      0x10        /* IDirect3DDevice_Mac* */
#define VB_SIZE        0x30
#define VB_DATA        0x38        /* the plain memory */
#define VB_LOCKS       0x50        /* locks not yet unlocked */
#define VB_USE_MAP     0x5c        /* uint8: Lock maps the buffer object */
#define VB_GLBUF       0x6c        /* GL buffer name, 0: plain memory */
#define VB_IFACE       44          /* the IDirect3DVertexBuffer9 the game holds is the object + 44 */
#define DEV_ARRAY_BUF  0x2954      /* IDirect3DDevice_Mac: the GL_ARRAY_BUFFER bound (its cache) */
#define DEV_STREAMS    0x848       /* IDirect3DDevice_Mac: the 4 stream sources (vertex buffer objects) */

#define U32(p, off) (*(uint32_t *)((uint8_t *)(p) + (off)))
#define PTR(p, off) (*(uint8_t **)((uint8_t *)(p) + (off)))

#define VB_TABLE_BITS  13
#define VB_TABLE       (1u << VB_TABLE_BITS)   /* buffers followed */
#define VB_TABLE_MAX   (VB_TABLE * 3 / 4)
#define VB_MIN_SIZE    256
#define VB_MAX_SIZE    (4u << 20)  /* one upload of this size is a one time hitch of about 10 ms */
#define VB_QUIET       30          /* frames without a Lock before an upload */
#define VB_QUIET_MAX   960
#define VB_SOON        300         /* put back this soon after the upload: wait longer next time */
#define VB_UP_FRAME    (384u << 10) /* uploads in one frame (one buffer always) */
#define VB_VRAM_SPARE  (16u << 20) /* VRAM left for textures */
#define VB_GRAVE       2048
#define VB_GRAVE_FRAMES 4          /* frames before a buffer put back is deleted */
#define VB_CHECK_PIECE (128u << 10) /* a multiple of 8 (the hash goes 8 bytes at a time) */
#define VB_CHECK_US    15000

enum { VBS_PLAIN = 1, VBS_UP, VBS_GAME, VBS_NEVER };

typedef struct {
	uint8_t *vb;                /* the IDirect3DVertexBuffer_Mac, NULL: free slot */
	const uint8_t *mem;         /* while uploaded: the game's memory it came from */
	uint32_t hash;              /* of the bytes uploaded */
	uint32_t chk_a, chk_b;      /* the check's hash so far (vbh_t) */
	uint32_t size;
	uint32_t lock_frame;        /* the last Lock (or when first seen) */
	uint32_t up_frame;
	uint32_t gen;               /* changes at every upload and put back */
	uint32_t check_off;         /* where the check goes on */
	GLuint id;                  /* our GL buffer while uploaded */
	uint16_t quiet;
	uint8_t state;
	uint8_t dirty;              /* the check found the game's memory changed */
	uint8_t want;               /* GL thread on: to be uploaded before the swap */
} vbe_t;

static int vb_on;
static plat_mutex_t vb_lock;
static vbe_t *vb_table;
static uint32_t vb_count;
static uint32_t vb_budget;
static uint32_t vb_bytes, vb_now;           /* uploaded now */
static uint32_t vb_frame_up;                /* bytes uploaded this frame */
static volatile int vb_dirty_pending;
static struct { GLuint id; uint8_t *dev; uint32_t frame; } vb_grave[VB_GRAVE];
static int vb_grave_n;
static int vb_gl_thread;                    /* the thread that presents frames */
/* With the GL thread on, uploads wait for the end of the frame
 * (vbgpu_before_swap): vitaGL can only be used here while it is still. */
static uint32_t vb_want_n;
static int vb_upload_now;
static uint8_t *vb_dev;                     /* the game's IDirect3DDevice_Mac */

/* statistics */
static uint32_t st_up, st_back, st_changed, st_no_room, st_table_full, st_gone, st_leaked;
static uint64_t st_up_bytes, st_checked;
static uint32_t rp_up, rp_back, rp_changed, rp_no_room, rp_gone;
static uint64_t rp_up_bytes, rp_checked;

static int (*real_lock)(void *vb, unsigned off, unsigned size, void **out, unsigned long flags);
static int (*real_lock_t44)(void *vb9, unsigned off, unsigned size, void **out, unsigned long flags);
static void *(*real_dtor)(void *vb);
static int (*real_set_stream)(void *dev, unsigned stream, void *vb9, unsigned off, unsigned stride);
static int (*real_set_stream_t12)(void *dev12, unsigned stream, void *vb9, unsigned off, unsigned stride);

/* ---- the table (linear probing, deletion by backward shift) ---- */

static inline uint32_t vb_home(const void *vb) {
	return ((uint32_t)(uintptr_t)vb >> 3) * 2654435761u >> (32 - VB_TABLE_BITS);
}

static vbe_t *vb_find(const void *vb) {
	uint32_t i = vb_home(vb);
	for (;;) {
		vbe_t *e = &vb_table[i];
		if (e->vb == vb)
			return e;
		if (e->vb == NULL)
			return NULL;
		i = (i + 1) & (VB_TABLE - 1);
	}
}

static vbe_t *vb_add(uint8_t *vb, uint32_t frame) {
	if (vb_count >= VB_TABLE_MAX) {
		st_table_full++;
		return NULL;
	}
	uint32_t i = vb_home(vb);
	while (vb_table[i].vb != NULL)
		i = (i + 1) & (VB_TABLE - 1);
	vbe_t *e = &vb_table[i];
	memset(e, 0, sizeof(*e));
	e->vb = vb;
	e->lock_frame = frame;
	e->quiet = VB_QUIET;
	e->state = VBS_PLAIN;
	vb_count++;
	return e;
}

static void vb_remove(vbe_t *e) {
	uint32_t i = (uint32_t)(e - vb_table), j = i;
	for (;;) {
		j = (j + 1) & (VB_TABLE - 1);
		if (vb_table[j].vb == NULL)
			break;
		uint32_t k = vb_home(vb_table[j].vb);
		/* the entry at j moves into the hole when its probe path from k passes i */
		int moves = j > i ? (k <= i || k > j) : (k <= i && k > j);
		if (moves) {
			vb_table[i] = vb_table[j];
			i = j;
		}
	}
	memset(&vb_table[i], 0, sizeof(vbe_t));
	vb_count--;
}

typedef struct { uint32_t a, b; } vbh_t;

static inline void vbh_init(vbh_t *h, uint32_t size) {
	h->a = 2166136261u ^ size;
	h->b = 0x9747b28cu;
}

static void vbh_run(vbh_t *h, const uint8_t *p, uint32_t n) {
	uint32_t a = h->a, b = h->b, done = 0;
	if (((uintptr_t)p & 3) == 0) {
		const uint32_t *w = (const uint32_t *)p;
		uint32_t pairs = n >> 3;
		for (uint32_t i = 0; i < pairs; i++) {
			a = (a ^ w[2 * i]) * 16777619u;
			b = (b ^ w[2 * i + 1]) * 16777619u;
		}
		done = pairs << 3;
	}
	for (uint32_t i = done; i < n; i++)
		a = (a ^ p[i]) * 16777619u;
	h->a = a;
	h->b = b;
}

static inline uint32_t vbh_end(const vbh_t *h) {
	return h->a ^ (h->b * 0x85ebca6bu);
}

/* Copies n bytes into GPU memory and returns their hash (vbh). */
static uint32_t vb_copy_hash(uint8_t *dst, const uint8_t *src, uint32_t n) {
	vbh_t h;
	vbh_init(&h, n);
	if ((((uintptr_t)dst | (uintptr_t)src) & 3) == 0) {
		const uint32_t *s = (const uint32_t *)src;
		uint32_t *d = (uint32_t *)dst;
		uint32_t pairs = n >> 3, a = h.a, b = h.b;
		for (uint32_t i = 0; i < pairs; i++) {
			uint32_t x = s[2 * i], y = s[2 * i + 1];
			d[2 * i] = x;
			d[2 * i + 1] = y;
			a = (a ^ x) * 16777619u;
			b = (b ^ y) * 16777619u;
		}
		h.a = a;
		h.b = b;
		uint32_t done = pairs << 3;
		memcpy(dst + done, src + done, n - done);
		vbh_run(&h, src + done, n - done);
	} else {
		memcpy(dst, src, n);
		vbh_run(&h, src, n);
	}
	return vbh_end(&h);
}

/* ---- upload and put back (game thread, under vb_lock) ---- */

/* The GL buffer goes to the graveyard; vbgpu_frame deletes it later. */
static void vb_bury(GLuint id, uint8_t *dev, uint32_t frame) {
	if (vb_grave_n < VB_GRAVE) {
		vb_grave[vb_grave_n].id = id;
		vb_grave[vb_grave_n].dev = dev;
		vb_grave[vb_grave_n].frame = frame;
		vb_grave_n++;
	} else {
		st_leaked++;                    /* never deleted: better than deleting off the GL thread */
	}
}

/* Back to plain memory: from now on the game draws and locks VB_DATA. */
static void vb_put_back(vbe_t *e, uint32_t frame) {
	uint8_t *vb = e->vb;
	if (U32(vb, VB_GLBUF) == e->id)
		U32(vb, VB_GLBUF) = 0;
	vb_bury(e->id, PTR(vb, VB_DEVICE), frame);
	vb_bytes -= e->size;
	vb_now--;
	e->id = 0;
	e->mem = NULL;
	e->gen++;
	e->check_off = 0;
}

static void vb_try_upload(vbe_t *e, uint32_t frame) {
	uint8_t *vb = e->vb;
	uint32_t size = U32(vb, VB_SIZE);
	const uint8_t *mem = PTR(vb, VB_DATA);

	if (U32(vb, VB_GLBUF) != 0) {
		e->state = VBS_GAME;            /* the game made it a buffer object itself */
		return;
	}
	if (mem == NULL || size < VB_MIN_SIZE || size > VB_MAX_SIZE) {
		e->state = VBS_NEVER;
		return;
	}
	if (U32(vb, VB_LOCKS) != 0)
		return;
	if (vb_frame_up != 0 && vb_frame_up + size > VB_UP_FRAME)
		return;                         /* the next frame */
	if (plat_thread_id() != vb_gl_thread)
		return;                         /* GL work only on the thread that presents frames */
	if (gt_active() && !vb_upload_now) {
		if (!e->want) {
			e->want = 1;
			vb_want_n++;
		}
		return;
	}
	if (vb_bytes + size > vb_budget || vglMemFree(VGL_MEM_VRAM) < VB_VRAM_SPARE + size) {
		st_no_room++;
		e->lock_frame = frame;          /* ask again later */
		return;
	}
	void *gpu = NULL;
	GLuint id = vgl_je_static_buffer(NULL, size, &gpu);   /* room only: the copy is ours */
	if (id == 0 || gpu == NULL) {
		st_no_room++;
		e->lock_frame = frame;
		return;
	}
	e->hash = vb_copy_hash(gpu, mem, size);
	U32(vb, VB_GLBUF) = id;     /* (VB_USE_MAP stays: every Lock puts the buffer back first) */
	e->id = id;
	e->mem = mem;
	e->size = size;
	e->up_frame = frame;
	e->gen++;
	e->check_off = 0;
	e->dirty = 0;
	e->state = VBS_UP;
	vb_bytes += size;
	vb_now++;
	vb_frame_up += size;
	st_up++;
	st_up_bytes += size;
}

/* ---- the hooks ---- */

static void vb_used(uint8_t *vb, int known_only) {
	uint32_t frame = gl_frame_number();
	plat_mutex_lock(&vb_lock);
	vbe_t *e = vb_find(vb);
	if (e == NULL && !known_only) {
		e = vb_add(vb, frame);
		if (vb_dev == NULL)
			vb_dev = PTR(vb, VB_DEVICE);
	}
	if (e != NULL && e->state == VBS_PLAIN && frame - e->lock_frame >= e->quiet)
		vb_try_upload(e, frame);
	plat_mutex_unlock(&vb_lock);
}

/* The game locks a buffer (it is about to write to it): put it back. */
static void vb_locked(uint8_t *vb) {
	uint32_t frame = gl_frame_number();
	plat_mutex_lock(&vb_lock);
	vbe_t *e = vb_find(vb);
	if (e == NULL)
		e = vb_add(vb, frame);
	if (e != NULL) {
		e->lock_frame = frame;
		if (e->state == VBS_UP) {
			vb_put_back(e, frame);
			st_back++;
			if (e->dirty) {
				e->state = VBS_NEVER;
				st_changed++;
			} else {
				e->state = VBS_PLAIN;
				if (frame - e->up_frame < VB_SOON && e->quiet < VB_QUIET_MAX)
					e->quiet *= 2;
			}
		}
	}
	plat_mutex_unlock(&vb_lock);
}

/* The game destroys a buffer: put back first (so its destructor finds
 * plain memory and makes no GL calls for our buffer), then the entry goes. */
static void vb_gone(uint8_t *vb) {
	uint32_t frame = gl_frame_number();
	plat_mutex_lock(&vb_lock);
	vbe_t *e = vb_find(vb);
	if (e != NULL) {
		if (e->state == VBS_UP) {
			vb_put_back(e, frame);
			st_gone++;
		}
		vb_remove(e);
	}
	plat_mutex_unlock(&vb_lock);
}

static int hook_lock(void *vb, unsigned off, unsigned size, void **out, unsigned long flags) {
	vb_locked(vb);
	return real_lock(vb, off, size, out, flags);
}

static int hook_lock_t44(void *vb9, unsigned off, unsigned size, void **out, unsigned long flags) {
	vb_locked((uint8_t *)vb9 - VB_IFACE);
	return real_lock_t44(vb9, off, size, out, flags);
}

static void *hook_dtor(void *vb) {
	vb_gone(vb);
	return real_dtor(vb);
}

static int hook_set_stream(void *dev, unsigned stream, void *vb9, unsigned off, unsigned stride) {
	if (vb9 != NULL)
		vb_used((uint8_t *)vb9 - VB_IFACE, 0);
	return real_set_stream(dev, stream, vb9, off, stride);
}

static int hook_set_stream_t12(void *dev12, unsigned stream, void *vb9, unsigned off, unsigned stride) {
	if (vb9 != NULL)
		vb_used((uint8_t *)vb9 - VB_IFACE, 0);
	return real_set_stream_t12(dev12, stream, vb9, off, stride);
}

/* ---- once a frame ---- */

/* GL thread on: the uploads asked for during the frame, with the GL thread
 * stopped (it has the frame's calls to finish first). */
void vbgpu_before_swap(void) {
	if (!vb_on || vb_want_n == 0)
		return;
	uint32_t frame = gl_frame_number();
	plat_mutex_lock(&vb_lock);
	vb_want_n = 0;
	gt_sync_loader("vertex buffer uploads");
	vb_upload_now = 1;
	for (uint32_t i = 0; i < VB_TABLE; i++) {
		vbe_t *e = &vb_table[i];
		if (e->vb == NULL || !e->want)
			continue;
		e->want = 0;
		if (e->state == VBS_PLAIN && frame - e->lock_frame >= e->quiet)
			vb_try_upload(e, frame);
	}
	vb_upload_now = 0;
	plat_mutex_unlock(&vb_lock);
}

void vbgpu_set_gl_thread(int tid) {
	vb_gl_thread = tid;
}

void vbgpu_frame(void) {
	if (!vb_on)
		return;
	vb_frame_up = 0;
	if (vb_gl_thread == 0)
		vb_gl_thread = plat_thread_id();
	/* a buffer that stays set as a stream source gets no SetStreamSource
	 * calls: look at the device's streams once a frame too */
	if (vb_dev != NULL) {
		for (int i = 0; i < 4; i++) {
			uint8_t *vb = PTR(vb_dev, DEV_STREAMS + 4 * i);
			if (vb != NULL)
				vb_used(vb, 1);
		}
	}
	if (vb_grave_n == 0 && !vb_dirty_pending)
		return;
	uint32_t frame = gl_frame_number();
	plat_mutex_lock(&vb_lock);
	int kept = 0;
	for (int i = 0; i < vb_grave_n; i++) {
		if (frame - vb_grave[i].frame >= VB_GRAVE_FRAMES) {
			GLuint id = vb_grave[i].id;
			uint8_t *dev = vb_grave[i].dev;
			if (dev != NULL && U32(dev, DEV_ARRAY_BUF) == id) {
				/* still bound, as far as the game knows: unbind it the way
				 * its destructor does before deleting a buffer object */
				gt_unbind_array_buffer(id);
				U32(dev, DEV_ARRAY_BUF) = 0;
			}
			gt_delete_buffer(id);       /* in queue order when the GL thread runs */
		} else {
			vb_grave[kept++] = vb_grave[i];
		}
	}
	vb_grave_n = kept;
	if (vb_dirty_pending) {
		vb_dirty_pending = 0;
		for (uint32_t i = 0; i < VB_TABLE; i++) {
			vbe_t *e = &vb_table[i];
			if (e->vb != NULL && e->state == VBS_UP && e->dirty) {
				vb_put_back(e, frame);
				e->state = VBS_NEVER;
				st_changed++;
			}
		}
	}
	plat_mutex_unlock(&vb_lock);
}

/* ---- the check (je_vbcheck) ---- */

static void vb_check_thread(void *arg) {
	(void)arg;
	uint32_t next = 0;
	for (;;) {
		plat_sleep_us(VB_CHECK_US);
		if (vb_now == 0)
			continue;
		uint8_t *vb = NULL;
		const uint8_t *mem = NULL;
		uint32_t gen = 0, off = 0, n = 0, idx = 0, size = 0;
		vbh_t h;
		plat_mutex_lock(&vb_lock);
		for (uint32_t k = 0; k < VB_TABLE; k++) {
			uint32_t i = (next + k) & (VB_TABLE - 1);
			vbe_t *e = &vb_table[i];
			if (e->vb != NULL && e->state == VBS_UP && !e->dirty) {
				idx = i;
				vb = e->vb;
				mem = e->mem;
				gen = e->gen;
				size = e->size;
				off = e->check_off;
				if (off == 0)
					vbh_init(&h, size);
				else {
					h.a = e->chk_a;
					h.b = e->chk_b;
				}
				n = size - off < VB_CHECK_PIECE ? size - off : VB_CHECK_PIECE;
				break;
			}
		}
		plat_mutex_unlock(&vb_lock);
		if (vb == NULL || n == 0)
			continue;
		vbh_run(&h, mem + off, n);
		plat_mutex_lock(&vb_lock);
		vbe_t *e = &vb_table[idx];
		if (e->vb == vb && e->gen == gen && e->state == VBS_UP) {
			st_checked += n;
			if (off + n < size) {
				e->check_off = off + n;
				e->chk_a = h.a;
				e->chk_b = h.b;
			} else {
				e->check_off = 0;
				if (vbh_end(&h) != e->hash) {
					e->dirty = 1;           /* changed without a Lock */
					vb_dirty_pending = 1;
				}
				next = idx + 1;             /* this one is done: the next buffer */
			}
		} else {
			next = idx + 1;
		}
		plat_mutex_unlock(&vb_lock);
	}
}

/* ---- set up and report ---- */

static int patch(so_module_t *core, const char *name, void *hook, int imports) {
	int n = so_patch_pointers(core, name, hook);
	if (imports)
		n += so_patch_import(core, name, hook);
	return n;
}

void vbgpu_install(so_module_t *core) {
	if (cfg_get_int("VertexBuffersOnGPU", 1) == 0) {
		log_printf("[vbgpu] off (VertexBuffersOnGPU=0)");
		return;
	}
	int mb = cfg_get_int("VertexBuffersOnGPUMB", 24);
	if (mb < 4)
		mb = 4;
	if (mb > 64)
		mb = 64;
	vb_budget = (uint32_t)mb << 20;

	static const char lock_name[] = "_ZN25IDirect3DVertexBuffer_Mac4LockEjjPPvm";
	static const char lock_t44_name[] = "_ZThn44_N25IDirect3DVertexBuffer_Mac4LockEjjPPvm";
	static const char d1_name[] = "_ZN25IDirect3DVertexBuffer_MacD1Ev";
	static const char d2_name[] = "_ZN25IDirect3DVertexBuffer_MacD2Ev";
	static const char ss_name[] = "_ZN19IDirect3DDevice_Mac15SetStreamSourceEjP22IDirect3DVertexBuffer9jj";
	static const char ss_t12_name[] = "_ZThn12_N19IDirect3DDevice_Mac15SetStreamSourceEjP22IDirect3DVertexBuffer9jj";
	real_lock = so_symbol(core, lock_name);
	real_lock_t44 = so_symbol(core, lock_t44_name);
	real_dtor = so_symbol(core, d1_name);
	real_set_stream = so_symbol(core, ss_name);
	real_set_stream_t12 = so_symbol(core, ss_t12_name);
	/* The layout check: ASLGetBufferStartOffset is
	 * "ldr r1, [r0, #0x6c]; cmp r1, #0; ite eq; ldreq r0, [r0, #0x38]". */
	const uint16_t *start = so_symbol(core, "_ZN25IDirect3DVertexBuffer_Mac23ASLGetBufferStartOffsetEj");
	if (start != NULL)
		start = (const uint16_t *)((uintptr_t)start & ~(uintptr_t)1);
	if (real_lock == NULL || real_lock_t44 == NULL || real_dtor == NULL || real_set_stream == NULL ||
	    real_set_stream_t12 == NULL || start == NULL || start[0] != 0x6ec1 || start[1] != 0x2900 ||
	    start[2] != 0xbf0c || start[3] != 0x6b80) {
		log_printf("[vbgpu] off: the game's vertex buffer code is not the one expected");
		return;
	}
	vb_table = calloc(VB_TABLE, sizeof(vbe_t));
	if (vb_table == NULL || plat_mutex_init(&vb_lock, "je_vbgpu") != 0) {
		log_printf("[vbgpu] off: no memory");
		return;
	}
	vb_on = 1;
	int locks = patch(core, lock_name, (void *)hook_lock, 1) + patch(core, lock_t44_name, (void *)hook_lock_t44, 1);
	int dtors = patch(core, d1_name, (void *)hook_dtor, 1) + patch(core, d2_name, (void *)hook_dtor, 1);
	int streams = patch(core, ss_name, (void *)hook_set_stream, 1) +
	              patch(core, ss_t12_name, (void *)hook_set_stream_t12, 1);
	if (plat_thread_start("je_vbcheck", vb_check_thread, NULL, 0x4000, 0) != 0)
		log_printf("[vbgpu] the check thread did not start");
	log_printf("[vbgpu] quiet vertex buffers go to the GPU (up to %d MB): Lock %d, destructor %d, SetStreamSource %d places hooked",
	           mb, locks, dtors, streams);
}

int vbgpu_report(char *out, int size) {
	if (!vb_on || size <= 1)
		return 0;
	uint32_t up = st_up - rp_up, back = st_back - rp_back, changed = st_changed - rp_changed;
	uint32_t no_room = st_no_room - rp_no_room, gone = st_gone - rp_gone;
	uint64_t up_bytes = st_up_bytes - rp_up_bytes, checked = st_checked - rp_checked;
	rp_up = st_up;
	rp_back = st_back;
	rp_changed = st_changed;
	rp_no_room = st_no_room;
	rp_gone = st_gone;
	rp_up_bytes = st_up_bytes;
	rp_checked = st_checked;
	if (vb_now == 0 && up == 0 && back == 0 && changed == 0)
		return 0;
	int n = snprintf(out, size,
	                 " | vertex buffers on the GPU: %u (%u KB) of %u followed; %u uploaded (%u KB), %u put back for a lock, %u destroyed, %u changed without a lock, %u had no room, %u KB checked",
	                 vb_now, vb_bytes >> 10, vb_count, up, (unsigned)(up_bytes >> 10), back, gone, changed, no_room,
	                 (unsigned)(checked >> 10));
	if (st_table_full != 0 && n < size)
		n += snprintf(out + n, size - n, " (table full %u times)", st_table_full);
	if (st_leaked != 0 && n < size)
		n += snprintf(out + n, size - n, " (%u never deleted)", st_leaked);
	return n < size ? n : size - 1;
}
