#include <elf.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bionic.h"
#include "config.h"
#include "d3dq.h"
#include "glthread.h"
#include "guicache.h"
#include "log.h"
#include "plat.h"
#include "prof.h"
#include "so_util.h"
#include "usercfg.h"
#include "vbgpu.h"

#define DQ_STUBS        1024
#define DQ_BUFS         4096           /* buffer table (power of two) */
#define DQ_RETIRE       512            /* old buffer memory, freed DQ_RETIRE_FRAMES later */
#define DQ_RETIRE_FRAMES 2
#define DQ_MAX_COPY     (1u << 20)     /* bigger argument data: the call waits instead */
#define DQ_MAX_RENAME_COPY (256u << 10)
#define DQ_TRIAL_PATH   DATA_PATH "/d3dthread_trial"

/* D3D values */
#define D3DLOCK_READONLY    0x10
#define D3DLOCK_NOOVERWRITE 0x1000
#define D3DLOCK_DISCARD     0x2000
#define D3DUSAGE_DYNAMIC    0x200
#define D3DFMT_INDEX32      102

/* Aspyr's buffer objects (vbgpu.c has the vertex buffer's) */
#define RES_USAGE   0x14
#define BUF_SIZE    0x30
#define BUF_DATA    0x38
#define IB_GLBUF    0x34
#define BUF_IFACE   44                 /* the IDirect3D*Buffer9 the game holds is the object + 44 */

/* Shared with d3dq_stubs.S */
uintptr_t d3dq_gl_tp;
volatile uint32_t d3dq_mode;
void *d3dq_orig[DQ_STUBS];
uint64_t d3dq_dispatch(uint32_t idx, uint32_t *args);
#ifdef GT_HOST
/* the host test (tools/gtsim): no stubs, and calls take up to 12 words */
char d3dq_stubs[8 * DQ_STUBS];
static uint64_t d3dq_call(void *fn, const uint32_t *a, uint32_t nstack) {
	(void)nstack;
	typedef uint64_t (*f12_t)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
	                          uint32_t, uint32_t, uint32_t, uint32_t);
	return ((f12_t)fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11]);
}
#else
extern char d3dq_stubs[];
uint64_t d3dq_call(void *fn, const uint32_t *args, uint32_t nstack);
#endif

/* sdl_glue.c: the game thread's part of a frame's end, once the GL thread
 * has the Present */
void sdl_d3d_presented(void);

enum { K_SYNC, K_ASYNC, K_DRAW, K_PRESENT, K_SETVP, K_GETVP, K_RT, K_RESET, K_LOCK, K_UNLOCK, K_CREATEBUF, K_CONST0,
       K_DIRECT, K_SETRS, K_GETRS, K_SBBEGIN, K_SBEND };
enum { MA_NONE, MA_PTR, MA_CNT, MA_CLEAR, MA_DPUP, MA_DIPUP };

typedef struct {
	const char *cls;            /* the class as mangled: length and name */
	const char *method;         /* the rest of the mangled name after the class */
	uint8_t kind, marshal, nargs, ptr, cnt;
	uint16_t size;              /* MA_PTR: bytes; MA_CNT: bytes per count */
} dq_rule_t;

#define DEV "19IDirect3DDevice_Mac"
#define VB "25IDirect3DVertexBuffer_Mac"
#define IB "24IDirect3DIndexBuffer_Mac"
static const dq_rule_t dq_rules[] = {
	/* Aspyr's SetRenderState stores the value as it is (or records it while a
	 * state block is being recorded), GetRenderState reads it back */
	{ DEV, "14SetRenderStateE19_D3DRENDERSTATETYPEm", K_SETRS, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "14GetRenderStateE19_D3DRENDERSTATETYPEPm", K_GETRS, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "15BeginStateBlockEv", K_SBBEGIN, MA_NONE, 1, 0, 0, 0 },
	{ DEV, "13EndStateBlockEPP20IDirect3DStateBlock9", K_SBEND, MA_NONE, 2, 0, 0, 0 },
	/* copies what CreateVertexDeclaration stored, which never changes */
	{ "30IDirect3DVertexDeclaration_Mac", "14GetDeclarationEP18_D3DVERTEXELEMENT9Pj", K_DIRECT, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "15SetSamplerStateEm20_D3DSAMPLERSTATETYPEm", K_ASYNC, MA_NONE, 4, 0, 0, 0 },
	{ DEV, "20SetTextureStageStateEm25_D3DTEXTURESTAGESTATETYPEm", K_ASYNC, MA_NONE, 4, 0, 0, 0 },
	{ DEV, "10SetTextureEmP21IDirect3DBaseTexture9", K_ASYNC, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "15SetStreamSourceEjP22IDirect3DVertexBuffer9jj", K_ASYNC, MA_NONE, 5, 0, 0, 0 },
	{ DEV, "19SetStreamSourceFreqEjj", K_ASYNC, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "10SetIndicesEP21IDirect3DIndexBuffer9", K_ASYNC, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "20SetVertexDeclarationEP27IDirect3DVertexDeclaration9", K_ASYNC, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "6SetFVFEm", K_ASYNC, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "15SetVertexShaderEP22IDirect3DVertexShader9", K_ASYNC, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "14SetPixelShaderEP21IDirect3DPixelShader9", K_ASYNC, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "24SetVertexShaderConstantFEjPKfj", K_ASYNC, MA_CNT, 4, 2, 3, 16 },
	{ DEV, "24SetVertexShaderConstantIEjPKij", K_ASYNC, MA_CNT, 4, 2, 3, 16 },
	{ DEV, "24SetVertexShaderConstantBEjPKij", K_ASYNC, MA_CNT, 4, 2, 3, 4 },
	{ DEV, "23SetPixelShaderConstantFEjPKfj", K_ASYNC, MA_CNT, 4, 2, 3, 16 },
	{ DEV, "23SetPixelShaderConstantIEjPKij", K_ASYNC, MA_CNT, 4, 2, 3, 16 },
	{ DEV, "23SetPixelShaderConstantBEjPKij", K_ASYNC, MA_CNT, 4, 2, 3, 4 },
	{ DEV, "12SetTransformE22_D3DTRANSFORMSTATETYPEPK10_D3DMATRIX", K_ASYNC, MA_PTR, 3, 2, 0, 64 },
	{ DEV, "17MultiplyTransformE22_D3DTRANSFORMSTATETYPEPK10_D3DMATRIX", K_ASYNC, MA_PTR, 3, 2, 0, 64 },
	{ DEV, "11SetViewportEPK13_D3DVIEWPORT9", K_SETVP, MA_PTR, 2, 1, 0, 24 },
	{ DEV, "11GetViewportEP13_D3DVIEWPORT9", K_GETVP, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "14SetScissorRectEPK7tagRECT", K_ASYNC, MA_PTR, 2, 1, 0, 16 },
	{ DEV, "11SetMaterialEPK13_D3DMATERIAL9", K_ASYNC, MA_PTR, 2, 1, 0, 68 },
	{ DEV, "8SetLightEmPK10_D3DLIGHT9", K_ASYNC, MA_PTR, 3, 2, 0, 104 },
	{ DEV, "11LightEnableEmi", K_ASYNC, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "12SetClipPlaneEmPKf", K_ASYNC, MA_PTR, 3, 2, 0, 16 },
	{ DEV, "15SetRenderTargetEmP17IDirect3DSurface9", K_RT, MA_NONE, 3, 0, 0, 0 },
	{ DEV, "22SetDepthStencilSurfaceEP17IDirect3DSurface9", K_ASYNC, MA_NONE, 2, 0, 0, 0 },
	{ DEV, "10BeginSceneEv", K_ASYNC, MA_NONE, 1, 0, 0, 0 },
	{ DEV, "8EndSceneEv", K_ASYNC, MA_NONE, 1, 0, 0, 0 },
	{ DEV, "5ClearEmPK8_D3DRECTmmfm", K_ASYNC, MA_CLEAR, 7, 0, 0, 0 },
	{ DEV, "13DrawPrimitiveE17_D3DPRIMITIVETYPEjj", K_DRAW, MA_NONE, 4, 0, 0, 0 },
	{ DEV, "20DrawIndexedPrimitiveE17_D3DPRIMITIVETYPEijjjj", K_DRAW, MA_NONE, 7, 0, 0, 0 },
	{ DEV, "15DrawPrimitiveUPE17_D3DPRIMITIVETYPEjPKvj", K_DRAW, MA_DPUP, 5, 0, 0, 0 },
	{ DEV, "22DrawIndexedPrimitiveUPE17_D3DPRIMITIVETYPEjjjPKv10_D3DFORMATS2_j", K_DRAW, MA_DIPUP, 9, 0, 0, 0 },
	/* Present reads none of its arguments (it resolves the frame and swaps) */
	{ DEV, "7PresentEPK7tagRECTS2_P6HWND__PK8_RGNDATA", K_PRESENT, MA_NONE, 5, 0, 0, 0 },
	{ DEV, "5ResetEP23_D3DPRESENT_PARAMETERS_", K_RESET, MA_NONE, 2, 0, 0, 0 },
	/* Aspyr's TestCooperativeLevel is "return D3D_OK" */
	{ DEV, "20TestCooperativeLevelEv", K_CONST0, MA_NONE, 1, 0, 0, 0 },
	{ DEV, "18CreateVertexBufferEjmm8_D3DPOOLPP22IDirect3DVertexBuffer9PPv", K_CREATEBUF, MA_NONE, 7, 5, 0, 0 },
	{ DEV, "17CreateIndexBufferEjm10_D3DFORMAT8_D3DPOOLPP21IDirect3DIndexBuffer9PPv", K_CREATEBUF, MA_NONE, 7, 5,
	  0, 0 },
	{ VB, "4LockEjjPPvm", K_LOCK, MA_NONE, 5, 0, 0, 0 },
	{ VB, "6UnlockEv", K_UNLOCK, MA_NONE, 1, 0, 1, 0 },   /* cnt = 1: a buffer */
	{ IB, "4LockEjjPPvm", K_LOCK, MA_NONE, 5, 1, 0, 0 },   /* ptr = 1: an index buffer */
	{ IB, "6UnlockEv", K_UNLOCK, MA_NONE, 1, 0, 1, 0 },
	{ "20IDirect3DTexture_Mac", "10UnlockRectEj", K_UNLOCK, MA_NONE, 2, 0, 0, 0 },
	{ "24IDirect3DCubeTexture_Mac", "10UnlockRectE17_D3DCUBEMAP_FACESj", K_UNLOCK, MA_NONE, 3, 0, 0, 0 },
	{ "20IDirect3DSurface_Mac", "10UnlockRectEv", K_UNLOCK, MA_NONE, 1, 0, 0, 0 },
};
#define DQ_NUM_RULES ((int)(sizeof(dq_rules) / sizeof(dq_rules[0])))

/* The classes whose functions all go through the stubs. */
static const char *const dq_classes[] = {
	DEV, VB, IB, "20IDirect3DTexture_Mac", "24IDirect3DCubeTexture_Mac", "24IDirect3DBaseTexture_Mac",
	"20IDirect3DSurface_Mac", "21IDirect3DResource_Mac", "25IDirect3DVertexShader_Mac",
	"24IDirect3DPixelShader_Mac", "30IDirect3DVertexDeclaration_Mac", "19IDirect3DQuery9_Mac",
	"23IDirect3DStateBlock_Mac", "22IDirect3DSwapChain_Mac", "13IDirect3D_Mac",
};
#define DQ_NUM_CLASSES ((int)(sizeof(dq_classes) / sizeof(dq_classes[0])))

/* One hooked function (one original target). */
typedef struct {
	const char *name;           /* a symbol that names it */
	uint8_t kind, marshal, nargs, ptr, cnt, is_ib, device, get;
	uint8_t vp_risk;            /* may change the viewport GetViewport answers (device, state block, surface) */
	uint8_t rs_risk;            /* may change render states behind the copy (device, state block) */
	uint16_t size;
	uint16_t adj;               /* the thunk's this adjustment */
	uint32_t calls, waits, wait_us;   /* this report window (game thread) */
} dq_fn_t;

static dq_fn_t dq_fn[DQ_STUBS];
static uint32_t dq_nfn;
static int dq_cfg;                     /* D3DThread=1 and the hooks are in */
static int dq_wanted_flag;
static int dq_rule_hits[DQ_NUM_RULES];
static uint32_t dq_slots, dq_ptrs, dq_skipped, dq_auto_direct;

/* GetViewport's copy, and the render target the game set last (a new one
 * resets the viewport to its size; the same one again changes nothing) */
static uint32_t dq_vp[6];
static int dq_vp_valid;
static uint32_t dq_rt;

#define DQ_RS 256
static uint32_t dq_rs_val[DQ_RS];
static uint8_t dq_rs_known[DQ_RS];
static volatile uint8_t dq_rs_bad[DQ_RS];       /* written by the GL thread */
static uintptr_t dq_rs_dev;
static int dq_rs_recording;                     /* between BeginStateBlock and EndStateBlock */
static volatile uint32_t dq_rs_checked, dq_rs_wrong;   /* GL thread, since the start */

static void dq_rs_clear(void) {
	memset(dq_rs_known, 0, sizeof(dq_rs_known));
}

static void dq_rs_learn(uintptr_t dev, uint32_t state, uint32_t v) {
	if (dq_rs_recording || state >= DQ_RS)
		return;
	if (dev != dq_rs_dev) {
		dq_rs_clear();
		dq_rs_dev = dev;
	}
	dq_rs_val[state] = v;
	dq_rs_known[state] = 1;
}

/* The game thread's view of the buffers it locks in plain memory. */
typedef struct {
	uint8_t *obj;
	uint8_t *mem;               /* the memory the game writes (NULL: read it from the object) */
	uint32_t size;
	uint8_t locked;
} dq_buf_t;
static dq_buf_t dq_bufs[DQ_BUFS];
static uint32_t dq_buf_used;

/* Statistics (game thread), per report window */
static struct {
	uint32_t queued, waited, wait_us, wait_max_us;
	uint32_t up_draws, up_bytes;
	uint32_t lk_discard, lk_copy, lk_direct, lk_waited, lk_gl;
	uint32_t vp_answers, vp_asks;
	uint32_t presents, foreign;
	uint32_t too_big;
	uint32_t direct;
	uint32_t rs_answers, rs_asks, rs_checks;
} ds;
static volatile uint32_t dq_lock_mismatch;   /* GL thread */

/* ---- names ---- */

/* Parses "_ZN<class><rest>" or "_ZThn<n>_N<class><rest>": the class with its
 * length digits, and the this adjustment of a thunk. */
static int dq_parse(const char *s, const char **cls, uint32_t *cls_len, const char **rest, uint32_t *adj) {
	*adj = 0;
	if (strncmp(s, "_ZThn", 5) == 0) {
		s += 5;
		uint32_t v = 0;
		while (*s >= '0' && *s <= '9')
			v = v * 10 + (uint32_t)(*s++ - '0');
		if (*s++ != '_' || *s++ != 'N')
			return 0;
		*adj = v;
	} else if (strncmp(s, "_ZN", 3) == 0) {
		s += 3;
	} else {
		return 0;
	}
	const char *p = s;
	uint32_t len = 0;
	while (*p >= '0' && *p <= '9')
		len = len * 10 + (uint32_t)(*p++ - '0');
	if (len == 0)
		return 0;
	for (uint32_t i = 0; i < len; i++)
		if (p[i] == '\0')
			return 0;
	*cls = s;
	*cls_len = (uint32_t)(p - s) + len;
	*rest = p + len;
	return 1;
}

/* "Device::SetRenderState" for the log */
static void dq_short_name(const char *sym, char *out, int size) {
	const char *cls, *rest;
	uint32_t cls_len, adj;
	if (!dq_parse(sym, &cls, &cls_len, &rest, &adj)) {
		snprintf(out, size, "%.40s", sym);
		return;
	}
	const char *c = cls;
	while (*c >= '0' && *c <= '9')
		c++;
	int clen = (int)(cls + cls_len - c);
	if (clen > 9 && strncmp(c, "IDirect3D", 9) == 0) {
		c += 9;
		clen -= 9;
	}
	if (clen > 4 && strncmp(c + clen - 4, "_Mac", 4) == 0)
		clen -= 4;
	if (clen == 0) {
		c = "D3D";
		clen = 3;
	}
	uint32_t mlen = 0;
	const char *m = rest;
	while (*m >= '0' && *m <= '9')
		mlen = mlen * 10 + (uint32_t)(*m++ - '0');
	if (mlen == 0 || mlen > 40) {
		snprintf(out, size, "%.*s::?", clen, c);
		return;
	}
	snprintf(out, size, "%.*s::%.*s", clen, c, (int)mlen, m);
}

/* ---- hooks ---- */

typedef struct {
	so_module_t *core;
	uint8_t *want;              /* per symbol: one of the classes */
} dq_ctx_t;

static int dq_class_index(const char *cls, uint32_t cls_len) {
	for (int i = 0; i < DQ_NUM_CLASSES; i++)
		if (strlen(dq_classes[i]) == cls_len && memcmp(dq_classes[i], cls, cls_len) == 0)
			return i;
	return -1;
}

static void dq_classify(dq_fn_t *f, const char *sym) {
	const char *cls, *rest;
	uint32_t cls_len, adj;
	if (!dq_parse(sym, &cls, &cls_len, &rest, &adj))
		return;
	f->adj = (uint16_t)adj;
	f->device = cls_len == strlen(DEV) && memcmp(cls, DEV, cls_len) == 0;
	/* a method name that starts with Get: answers, changes nothing */
	const char *m = rest;
	while (*m >= '0' && *m <= '9')
		m++;
	f->get = strncmp(m, "Get", 3) == 0 || strncmp(m, "Test", 4) == 0 || strncmp(m, "Check", 5) == 0;
	/* reference counting changes no state (a surface's Release may destroy
	 * the render target, so that one stays a risk for the viewport) */
	int refs = strncmp(m, "AddRef", 6) == 0 || strncmp(m, "Release", 7) == 0 || strncmp(m, "QueryInterface", 14) == 0;
	int sblock = cls_len == strlen("23IDirect3DStateBlock_Mac") && memcmp(cls, "23IDirect3DStateBlock_Mac", cls_len) == 0;
	f->rs_risk = !f->get && !refs && (f->device || sblock);

	f->vp_risk = !f->get && !(refs && (f->device || sblock)) &&
	             (f->device || sblock ||
	              (cls_len == strlen("20IDirect3DSurface_Mac") && memcmp(cls, "20IDirect3DSurface_Mac", cls_len) == 0));
	for (int i = 0; i < DQ_NUM_RULES; i++) {
		const dq_rule_t *r = &dq_rules[i];
		if (strlen(r->cls) != cls_len || memcmp(r->cls, cls, cls_len) != 0 || strcmp(r->method, rest) != 0)
			continue;
		f->kind = r->kind;
		f->marshal = r->marshal;
		f->nargs = r->nargs;
		f->ptr = r->ptr;
		f->cnt = r->cnt;
		f->size = r->size;
		if (r->kind == K_LOCK) {
			f->is_ib = r->ptr == 1;
			f->ptr = 0;
		}
		if (r->kind == K_UNLOCK) {
			f->is_ib = r->cnt == 1 ? 2 : 0;   /* 2: a buffer's Unlock */
			f->cnt = 0;
		}
		dq_rule_hits[i]++;
		return;
	}
}

static int dq_trivial(uintptr_t a) {
	if (!(a & 1))
		return 0;
	const uint16_t *h = (const uint16_t *)(a & ~(uintptr_t)1);
	if (h[0] == 0x4770)                                          /* bx lr */
		return 1;
	if ((h[0] & 0xff00) == 0x2000 && h[1] == 0x4770)             /* movs r0, #imm; bx lr */
		return 1;
	if ((h[0] & 0xf83f) == 0x6800 && h[1] == 0x4770)             /* ldr r0, [r0, #imm]; bx lr */
		return 1;
	if (h[0] == 0xf8d0 && (h[1] & 0xf000) == 0 && h[2] == 0x4770)   /* ldr.w r0, [r0, #imm]; bx lr */
		return 1;
	return 0;
}

static uintptr_t dq_redirect(void *vctx, uint32_t sym, const char *name, uintptr_t addr, uintptr_t cur, int kind) {
	dq_ctx_t *ctx = vctx;
	if (sym >= ctx->core->num_syms || !ctx->want[sym] || cur == 0)
		return 0;
	/* the function itself, or another hook of ours (not inside any module) */
	if (cur != addr && so_find_by_addr_u(cur) != NULL) {
		dq_skipped++;
		return 0;
	}
	uint32_t i;
	for (i = 0; i < dq_nfn; i++)
		if ((uintptr_t)d3dq_orig[i] == cur)
			break;
	if (i == dq_nfn) {
		if (dq_nfn >= DQ_STUBS) {
			dq_skipped++;
			return 0;
		}
		dq_nfn++;
		d3dq_orig[i] = (void *)cur;
		dq_fn[i].name = name;
		dq_fn[i].kind = K_SYNC;
		dq_classify(&dq_fn[i], name);
		if ((dq_fn[i].kind == K_SYNC || dq_fn[i].kind == K_ASYNC) && cur == addr && dq_trivial(cur)) {
			dq_fn[i].kind = K_DIRECT;
			dq_auto_direct++;
		}
	}
	if (kind == 0)
		dq_slots++;
	else
		dq_ptrs++;
	return (uintptr_t)(d3dq_stubs + 8 * i);
}

int d3dq_wanted(void) {
	return dq_wanted_flag;
}

#ifdef GT_HOST
int d3dq_test_add(const char *name, void *fn) {
	uint32_t i = dq_nfn++;
	d3dq_orig[i] = fn;
	dq_fn[i].name = name;
	dq_fn[i].kind = K_SYNC;
	dq_classify(&dq_fn[i], name);
	return (int)i;
}

void d3dq_test_enable(void) {
	dq_cfg = 1;
	dq_wanted_flag = 1;
}

int d3dq_test_trivial(uintptr_t a) {
	return dq_trivial(a);
}
#endif

/* ---- UI tasks ---- */

#define DQ_UITASK_SYM  "_ZN3ASL11ASL_AppBase16InternalDoUITaskEONSt3__113packaged_taskIFvvEEE"
#define DQ_TASKRUN_SYM "_ZNSt3__113packaged_taskIFvvEEclEv"
static void (*dq_uitask_orig)(void *self, void *task);
static void (*dq_task_run)(void *task);
static volatile uint32_t dq_uitasks;           /* run on the GL thread, since the start */

static void dq_uitask(void *self, void *task) {
	if (d3dq_gl_tp != 0 && gt_tp() == d3dq_gl_tp && dq_task_run != NULL) {
		uint32_t n = dq_uitasks++;
		if (n < 4) {
			uintptr_t ra = (uintptr_t)__builtin_return_address(0);
			so_module_t *m = so_find_by_addr_u(ra);
			log_printf("[d3d] a UI task on the GL thread (from %s + 0x%x): run there at once", m ? m->name : "?",
			           (unsigned)(ra - (m ? m->base : 0)));
		}
		dq_task_run(task);
		return;
	}
	dq_uitask_orig(self, task);
}

#ifdef GT_HOST
void *d3dq_test_uitask(void *orig, void *run) {
	dq_uitask_orig = (void (*)(void *, void *))orig;
	dq_task_run = (void (*)(void *))run;
	return (void *)dq_uitask;
}
#endif

void d3dq_init(so_module_t *core) {
	int want = cfg_get_int("D3DThread", 1) != 0;
	if (!want) {
		log_printf("[d3d] off (D3DThread=0): the D3D layer runs on the game thread");
		return;
	}
	if (!cfg_get_int("GLThread", 1)) {
		log_printf("[d3d] D3DThread=1 needs GLThread=1: off");
		return;
	}
	if (guicache_every() > 1) {
		log_printf("[d3d] D3DThread=1 needs GuiEvery=1 (the HUD copy draws on the game thread): off");
		return;
	}
	plat_trial_found(DQ_TRIAL_PATH); /* consume legacy marker */
	/* UI tasks the layer hands on from the GL thread run there (dq_uitask);
	 * without that hook a gamma ramp or cursor call would hang the game */
	dq_uitask_orig = (void (*)(void *, void *))so_symbol(core, DQ_UITASK_SYM);
	/* a template instance: the game library has its own copy (weak) */
	dq_task_run = (void (*)(void *))so_symbol(core, DQ_TASKRUN_SYM);
	if (dq_task_run == NULL)
		dq_task_run = (void (*)(void *))so_symbol_any(DQ_TASKRUN_SYM);
	if (dq_uitask_orig == NULL || dq_task_run == NULL ||
	    so_patch_import(core, DQ_UITASK_SYM, (void *)dq_uitask) == 0) {
		log_printf("[d3d] no hook for the layer's UI tasks: off");
		return;
	}
	dq_ctx_t ctx = { core, calloc(core->num_syms, 1) };
	if (!ctx.want) {
		log_printf("[d3d] no memory: off");
		return;
	}
	const Elf32_Sym *syms = core->symtab;
	uint32_t wanted = 0;
	for (uint32_t i = 1; i < core->num_syms; i++) {
		const Elf32_Sym *s = &syms[i];
		if (s->st_shndx == 0 || s->st_value == 0 || ELF32_ST_TYPE(s->st_info) != STT_FUNC)
			continue;
		const char *cls, *rest;
		uint32_t cls_len, adj;
		if (!dq_parse(core->strtab + s->st_name, &cls, &cls_len, &rest, &adj))
			continue;
		if (dq_class_index(cls, cls_len) < 0)
			continue;
		ctx.want[i] = 1;
		wanted++;
	}
	int changed = so_redirect(core, dq_redirect, &ctx);
	free(ctx.want);
	plat_flush_caches(d3dq_stubs, 8 * DQ_STUBS);

	int missing = 0;
	for (int i = 0; i < DQ_NUM_RULES; i++) {
		if (dq_rule_hits[i])
			continue;
		if (missing++ < 6)
			log_printf("[d3d] no hooked function for %s%s", dq_rules[i].cls, dq_rules[i].method);
	}
	uint32_t queued = 0;
	for (uint32_t i = 0; i < dq_nfn; i++)
		queued += dq_fn[i].kind != K_SYNC && dq_fn[i].kind != K_DIRECT;
	dq_cfg = 1;
	dq_wanted_flag = 1;
	log_printf("[d3d] D3DThread=1: %u functions of the D3D layer (%u symbols) go through the stubs, %u of them "
	           "queued or answered without waiting, %u run where they are called (%u of those return a constant or "
	           "a field); %u call slots and %u vtable entries (%d words changed, %u left alone); the layer moves to "
	           "the GL thread on the second frame with the GL thread",
	           dq_nfn, wanted, queued, dq_auto_direct + 1, dq_auto_direct, dq_slots, dq_ptrs, changed, dq_skipped);
}

/* ---- the GL thread's side ---- */

static void *dq_retired[DQ_RETIRE];
static uint32_t dq_retired_frame[DQ_RETIRE];
static uint32_t dq_retire_head, dq_retire_tail;   /* GL thread */
static uint32_t dq_gl_frames;                     /* GL thread: swaps of queued Presents */

static void dq_retire_free(uint32_t keep_frames) {
	while (dq_retire_tail != dq_retire_head) {
		uint32_t i = dq_retire_tail % DQ_RETIRE;
		if (dq_gl_frames - dq_retired_frame[i] < keep_frames)
			break;
		je_free(dq_retired[i]);
		dq_retire_tail++;
	}
}

static void dq_retire(void *p) {
	if (p == NULL)
		return;
	if (dq_retire_head - dq_retire_tail >= DQ_RETIRE)
		dq_retire_free(0);           /* full: the oldest go now */
	uint32_t i = dq_retire_head % DQ_RETIRE;
	dq_retired[i] = p;
	dq_retired_frame[i] = dq_gl_frames;
	dq_retire_head++;
}

void d3dq_run(const uint32_t *q) {
	d3dq_call((void *)q[0], q + 2, q[1] - 4);
}

typedef struct {
	void *fn;
	const uint32_t *args;
	uint64_t ret;
} dq_req_t;

void d3dq_run_wait(const uint32_t *q) {
	dq_req_t *req = (dq_req_t *)q[0];
	req->ret = d3dq_call(req->fn, req->args, 8);
}

static void dq_gl_lock(void *fn, uint32_t iface, uint8_t *obj, uint8_t *fresh, uint32_t off, uint32_t size,
                       uint32_t flags, uint8_t *given) {
	if (fresh) {
		uint8_t *old = *(uint8_t **)(obj + BUF_DATA);
		*(uint8_t **)(obj + BUF_DATA) = fresh;
		dq_retire(old);
	}
	void *p = NULL;
	int (*lock)(uint32_t, uint32_t, uint32_t, void **, uint32_t) = (int (*)(uint32_t, uint32_t, uint32_t, void **,
	                                                                       uint32_t))fn;
	int r = lock(iface, off, size, &p, flags);
	if ((r != 0 || p != given) && dq_lock_mismatch++ < 8)
		log_printf("[d3d] a queued Lock (flags 0x%x) got %p (result 0x%x); the game was given %p", flags, p,
		           (unsigned)r, given);
}

/* GL thread, in queue order: the layer's own GetRenderState against the
 * answer the game thread gave from its copy at this point of the queue. */
static void dq_gl_rs_check(void *fn, uint32_t self, uint32_t state, uint32_t given) {
	uint32_t v = 0;
	((uint32_t (*)(uint32_t, uint32_t, uint32_t *))fn)(self, state, &v);
	dq_rs_checked++;
	if (v != given) {
		dq_rs_bad[state & (DQ_RS - 1)] = 1;
		if (dq_rs_wrong++ < 8)
			log_printf("[d3d] GetRenderState(%u) answered 0x%x from the copy, the layer has 0x%x: asked from now on",
			           state, given, v);
	}
}

/* The swap of a queued Present (sdl_glue.c, on the GL thread). */
void d3dq_gl_frame(void) {
	dq_gl_frames++;
	dq_retire_free(DQ_RETIRE_FRAMES);
}

/* ---- the game thread's side ---- */

static uint64_t dq_wait_call(dq_fn_t *f, uint32_t idx, const uint32_t *args) {
	dq_req_t req = { d3dq_orig[idx], args, 0 };
	uint64_t t0 = plat_time_us();
	gt_d3d_call_wait(&req);
	uint32_t us = (uint32_t)(plat_time_us() - t0);
	f->waits++;
	f->wait_us += us;
	ds.waited++;
	ds.wait_us += us;
	if (us > ds.wait_max_us)
		ds.wait_max_us = us;
	return req.ret;
}

static uint32_t dq_vertex_count(uint32_t type, uint32_t prims) {
	switch (type) {
	case 1: return prims;               /* point list */
	case 2: return prims * 2;           /* line list */
	case 3: return prims + 1;           /* line strip */
	case 4: return prims * 3;           /* triangle list */
	case 5:                             /* triangle strip */
	case 6: return prims + 2;           /* triangle fan */
	}
	return 0;
}

/* Queues the call with the data its pointers show; 0 when it does not fit. */
static int dq_queue(uint32_t idx, const uint32_t *args, int publish) {
	dq_fn_t *f = &dq_fn[idx];
	uint32_t nargs = f->nargs < 4 ? 4 : f->nargs;
	const void *src[2] = { NULL, NULL };
	uint32_t len[2] = { 0, 0 };
	int at[2] = { 0, 0 };
	switch (f->marshal) {
	case MA_PTR:
		if (args[f->ptr]) {
			src[0] = (const void *)args[f->ptr];
			len[0] = f->size;
			at[0] = f->ptr;
		}
		break;
	case MA_CNT:
		if (args[f->ptr] && args[f->cnt]) {
			src[0] = (const void *)args[f->ptr];
			len[0] = args[f->cnt] * f->size;
			at[0] = f->ptr;
		}
		break;
	case MA_CLEAR:
		if (args[2] && args[1]) {
			src[0] = (const void *)args[2];
			len[0] = args[1] * 16;
			at[0] = 2;
		}
		break;
	case MA_DPUP:
		if (args[3]) {
			src[0] = (const void *)args[3];
			len[0] = dq_vertex_count(args[1], args[2]) * args[4];
			at[0] = 3;
			if (len[0] == 0 || len[0] > DQ_MAX_COPY) {
				ds.too_big++;
				return 0;
			}
		}
		break;
	case MA_DIPUP:
		if (args[5] && args[7]) {
			uint32_t n = dq_vertex_count(args[1], args[4]);
			uint32_t isize = args[6] == D3DFMT_INDEX32 ? 4 : 2;
			if (n == 0 || n > DQ_MAX_COPY / isize || args[8] == 0) {
				ds.too_big++;
				return 0;
			}
			uint32_t top = args[2] + args[3];        /* MinVertexIndex + NumVertices */
			if (isize == 2) {
				const uint16_t *ix = (const uint16_t *)args[5];
				for (uint32_t i = 0; i < n; i++)
					if (ix[i] >= top)
						top = ix[i] + 1u;
			} else {
				const uint32_t *ix = (const uint32_t *)args[5];
				for (uint32_t i = 0; i < n && top <= DQ_MAX_COPY; i++)
					if (ix[i] >= top)
						top = ix[i] + 1u;
			}
			src[0] = (const void *)args[5];
			len[0] = n * isize;
			at[0] = 5;
			src[1] = (const void *)args[7];
			len[1] = top > DQ_MAX_COPY ? DQ_MAX_COPY + 1 : top * args[8];
			at[1] = 7;
		} else if (args[5] || args[7]) {
			return 0;
		}
		break;
	}
	if (len[0] > DQ_MAX_COPY || len[1] > DQ_MAX_COPY) {
		ds.too_big++;
		return 0;
	}
	uint32_t data = ((len[0] + 3) & ~3u) + ((len[1] + 3) & ~3u);
	uint32_t *q = gt_d3d_put(2 + nargs, data);
	if (q == NULL) {
		ds.too_big++;
		return 0;
	}
	q[0] = (uint32_t)(uintptr_t)d3dq_orig[idx];
	q[1] = nargs;
	memcpy(q + 2, args, nargs * 4);
	uint8_t *d = (uint8_t *)(q + 2 + nargs);
	for (int i = 0; i < 2; i++) {
		if (len[i] == 0)
			continue;
		memcpy(d, src[i], len[i]);
		q[2 + at[i]] = (uint32_t)(uintptr_t)d;
		d += (len[i] + 3) & ~3u;
	}
	if (f->marshal == MA_DPUP || f->marshal == MA_DIPUP) {
		ds.up_draws++;
		ds.up_bytes += len[0] + len[1];
	}
	ds.queued++;
	if (publish)
		gt_publish();
	else
		gt_commit();
	return 1;
}

static void dq_rs_check(uint32_t idx, uint32_t self, uint32_t state, uint32_t given) {
	uint32_t *q = gt_d3d_put(2 + 4, 0);
	if (q == NULL)
		return;
	q[0] = (uint32_t)(uintptr_t)dq_gl_rs_check;
	q[1] = 4;
	q[2] = (uint32_t)(uintptr_t)d3dq_orig[idx];
	q[3] = self;
	q[4] = state;
	q[5] = given;
	gt_commit();
	ds.rs_checks++;
}

/* ---- buffers in plain memory ---- */

static dq_buf_t *dq_buf_find(uint8_t *obj, int add) {
	uint32_t h = ((uint32_t)(uintptr_t)obj >> 4) * 2654435761u;
	for (uint32_t n = 0; n < DQ_BUFS; n++) {
		dq_buf_t *b = &dq_bufs[(h + n) & (DQ_BUFS - 1)];
		if (b->obj == obj)
			return b;
		if (b->obj == NULL) {
			if (!add)
				return NULL;
			if (dq_buf_used >= DQ_BUFS * 3 / 4)
				return NULL;
			dq_buf_used++;
			b->obj = obj;
			b->mem = NULL;
			b->size = 0;
			b->locked = 0;
			return b;
		}
	}
	return NULL;
}

/* The table is full: everything queued runs first (no switch of memory is
 * waiting then), and the buffers are read from their objects again. */
static void dq_nop(void) {
}

static void dq_buf_clear(void) {
	static const uint32_t none[12];
	dq_req_t req = { (void *)dq_nop, none, 0 };      /* a call that does nothing: a full wait */
	gt_d3d_call_wait(&req);
	memset(dq_bufs, 0, sizeof(dq_bufs));
	dq_buf_used = 0;
	log_printf("[d3d] buffer table full: emptied");
}

static uint64_t dq_lock(uint32_t idx, uint32_t *args) {
	dq_fn_t *f = &dq_fn[idx];
	uint8_t *obj = (uint8_t *)args[0] - f->adj;
	uint32_t off = args[1], size = args[2], flags = args[4];
	void **out = (void **)args[3];
	/* plain memory: a dynamic vertex buffer, or an index buffer without a GL
	 * buffer (both fixed when the buffer was made) */
	int plain = f->is_ib ? *(uint32_t *)(obj + IB_GLBUF) == 0
	                     : (*(uint32_t *)(obj + RES_USAGE) & D3DUSAGE_DYNAMIC) != 0;
	if (!plain || out == NULL) {
		ds.lk_gl++;
		return dq_wait_call(f, idx, args);
	}
	dq_buf_t *b = dq_buf_find(obj, 1);
	if (b == NULL) {
		dq_buf_clear();
		b = dq_buf_find(obj, 1);
	}
	uint32_t total = *(uint32_t *)(obj + BUF_SIZE);
	if (b != NULL && b->mem == NULL) {
		b->mem = *(uint8_t **)(obj + BUF_DATA);
		b->size = total;
	}
	if (size == 0 && off <= total)
		size = total - off;
	if (b == NULL || b->locked || b->mem == NULL || b->size != total || off > total || size > total - off) {
		ds.lk_waited++;
		return dq_wait_call(f, idx, args);
	}
	uint8_t *fresh = NULL;
	if (flags & D3DLOCK_DISCARD) {
		fresh = je_malloc(total);
		if (fresh == NULL) {
			ds.lk_waited++;
			return dq_wait_call(f, idx, args);
		}
		ds.lk_discard++;
	} else if (!(flags & (D3DLOCK_NOOVERWRITE | D3DLOCK_READONLY))) {
		/* a plain lock: queued draws may still read the old memory */
		if (total > DQ_MAX_RENAME_COPY || (fresh = je_malloc(total)) == NULL) {
			ds.lk_waited++;
			return dq_wait_call(f, idx, args);
		}
		memcpy(fresh, b->mem, total);
		ds.lk_copy++;
	} else {
		ds.lk_direct++;
	}
	if (fresh)
		b->mem = fresh;
	uint32_t *q = gt_d3d_put(2 + 8, 0);
	if (q == NULL) {
		/* cannot happen (8 words): undo */
		ds.lk_waited++;
		return dq_wait_call(f, idx, args);
	}
	q[0] = (uint32_t)(uintptr_t)dq_gl_lock;
	q[1] = 8;
	q[2] = (uint32_t)(uintptr_t)d3dq_orig[idx];
	q[3] = args[0];
	q[4] = (uint32_t)(uintptr_t)obj;
	q[5] = (uint32_t)(uintptr_t)fresh;
	q[6] = off;
	q[7] = size;
	q[8] = flags;
	q[9] = (uint32_t)(uintptr_t)(b->mem + off);
	gt_commit();
	ds.queued++;
	*out = b->mem + off;
	b->locked = 1;
	return 0;
}

static uint64_t dq_unlock(uint32_t idx, uint32_t *args) {
	dq_fn_t *f = &dq_fn[idx];
	if (f->is_ib == 2) {
		dq_buf_t *b = dq_buf_find((uint8_t *)args[0] - f->adj, 0);
		if (b)
			b->locked = 0;
	}
	if (!dq_queue(idx, args, 0))
		return dq_wait_call(f, idx, args);
	return 0;
}

uint64_t d3dq_dispatch(uint32_t idx, uint32_t *args) {
	dq_fn_t *f = &dq_fn[idx];
	if (f->kind == K_DIRECT) {
		/* reads only what never changes, or a constant: right here */
		if (GT_MINE()) {
			f->calls++;
			ds.direct++;
		}
		return d3dq_call(d3dq_orig[idx], args, 8);
	}
	if (!GT_MINE()) {
		/* another thread: after what the game thread handed on, right here */
		static unsigned logged;
		ds.foreign++;
		if (logged < 8) {
			char name[64];
			dq_short_name(f->name, name, sizeof(name));
			logged++;
			log_printf("[d3d] %s called from thread 0x%x: runs there after the queue", name, plat_thread_id());
		}
		gt_d3d_drain(0);
		return d3dq_call(d3dq_orig[idx], args, 8);
	}
	f->calls++;
	switch (f->kind) {
	case K_ASYNC:
		if (dq_queue(idx, args, 0))
			return 0;
		break;
	case K_DRAW:
		if (dq_queue(idx, args, 1))
			return 0;
		break;
	case K_PRESENT: {
		if (!dq_queue(idx, args, 1))
			break;
		ds.presents++;
		uint8_t phase = g_phase;
		g_phase = PH_SWAP;
		gt_d3d_presented();
		g_phase = phase;
		sdl_d3d_presented();
		return 0;
	}
	case K_SETVP:
		if (args[1]) {
			memcpy(dq_vp, (const void *)args[1], sizeof(dq_vp));
			dq_vp_valid = 1;
		}
		if (dq_queue(idx, args, 0))
			return 0;
		dq_vp_valid = 0;
		break;
	case K_GETVP:
		if (dq_vp_valid && args[1]) {
			memcpy((void *)args[1], dq_vp, sizeof(dq_vp));
			ds.vp_answers++;
			return 0;
		} else {
			uint64_t r = dq_wait_call(f, idx, args);
			ds.vp_asks++;
			if ((uint32_t)r == 0 && args[1]) {
				memcpy(dq_vp, (const void *)args[1], sizeof(dq_vp));
				dq_vp_valid = 1;
			}
			return r;
		}
	case K_RT:
		/* only render target 0 set to another surface changes the viewport */
		if (args[1] == 0 && args[2] != 0 && args[2] != dq_rt) {
			dq_vp_valid = 0;
			dq_rt = args[2];
		}
		if (dq_queue(idx, args, 0))
			return 0;
		dq_vp_valid = 0;
		dq_rt = 0;
		break;
	case K_RESET:
		dq_vp_valid = 0;
		dq_rt = 0;
		dq_rs_clear();
		dq_rs_recording = 0;
		break;
	case K_CONST0:
		return 0;
	case K_SETRS:
		dq_rs_learn(args[0] - f->adj, args[1], args[2]);
		if (dq_queue(idx, args, 0))
			return 0;
		break;                  /* waited for: the copy is right then too */
	case K_GETRS: {
		uintptr_t dev = args[0] - f->adj;
		uint32_t state = args[1];
		uint32_t *out = (uint32_t *)args[2];
		if (out != NULL && state < DQ_RS && dev == dq_rs_dev && dq_rs_known[state] && !dq_rs_bad[state]) {
			uint32_t v = dq_rs_val[state];
			*out = v;
			ds.rs_answers++;
			dq_rs_check(idx, args[0], state, v);
			return 0;
		}
		uint64_t r = dq_wait_call(f, idx, args);
		ds.rs_asks++;
		if ((uint32_t)r == 0 && out != NULL)
			dq_rs_learn(dev, state, *out);
		return r;
	}
	case K_SBBEGIN:
	case K_SBEND:
		/* while a state block is recorded, SetRenderState only records */
		dq_rs_recording = f->kind == K_SBBEGIN;
		dq_rs_clear();
		dq_vp_valid = 0;
		dq_rt = 0;
		break;
	case K_LOCK:
		return dq_lock(idx, args);
	case K_UNLOCK:
		if (f->vp_risk)
			dq_vp_valid = 0;
		return dq_unlock(idx, args);
	case K_CREATEBUF: {
		uint64_t r = dq_wait_call(f, idx, args);
		void **pp = (void **)args[f->ptr];
		if ((uint32_t)r == 0 && pp && *pp) {
			dq_buf_t *b = dq_buf_find((uint8_t *)*pp - BUF_IFACE, 0);
			if (b) {
				b->mem = NULL;
				b->locked = 0;
			}
		}
		return r;
	}
	default:
		if (f->vp_risk) {
			dq_vp_valid = 0;
			dq_rt = 0;
		}
		if (f->rs_risk)
			dq_rs_clear();
		break;
	}
	return dq_wait_call(f, idx, args);
}

/* ---- turning it on ---- */

void d3dq_frame(void) {
	if (!dq_cfg || d3dq_mode || !gt_active() || gt_gl_tp == 0 || !gt_gl_big_stack)
		return;
	d3dq_gl_tp = gt_gl_tp;
	vbgpu_set_gl_thread(gt_gl_tid);
	gt_d3d_begin();
	__atomic_store_n(&d3dq_mode, 1, __ATOMIC_SEQ_CST);
	log_printf("[d3d] on: the D3D layer runs on the GL thread from here (frame %u)", prof_frame_count());
}

/* ---- reports ---- */

void d3dq_report(void) {
	if (!d3dq_mode)
		return;
	char line[1200];
	int n = snprintf(line, sizeof(line),
	                 "[d3d] %u calls queued, %u waited for (%u ms, longest %u us) | locks: %u new memory, %u copied, "
	                 "%u as they were, %u waited (+%u with GL buffers) | UP draws %u (%u KB copied) | GetViewport: "
	                 "%u from the copy, %u asked",
	                 ds.queued, ds.waited, ds.wait_us / 1000, ds.wait_max_us, ds.lk_discard, ds.lk_copy, ds.lk_direct,
	                 ds.lk_waited, ds.lk_gl, ds.up_draws, ds.up_bytes >> 10, ds.vp_answers, ds.vp_asks);
	static uint32_t checked_before;
	uint32_t checked = dq_rs_checked;
	if (n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - n,
		              " | GetRenderState: %u from the copy, %u asked, %u checked (%u wrong since the start)",
		              ds.rs_answers, ds.rs_asks, checked - checked_before, (unsigned)dq_rs_wrong);
	checked_before = checked;
	if (ds.direct && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - n, " | %u run where called", ds.direct);
	if (dq_uitasks && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - n, " | %u UI tasks run on the GL thread since the start",
		              (unsigned)dq_uitasks);
	if (ds.too_big && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - n, " | %u too big to queue", ds.too_big);
	if (ds.foreign && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - n, " | %u from other threads", ds.foreign);
	if (dq_lock_mismatch && n < (int)sizeof(line))
		n += snprintf(line + n, sizeof(line) - n, " | LOCK MISMATCH %u", dq_lock_mismatch);
	/* the functions the game waited for most */
	for (int k = 0; k < 8 && n < (int)sizeof(line) - 80; k++) {
		int best = -1;
		for (uint32_t i = 0; i < dq_nfn; i++)
			if (dq_fn[i].waits && (best < 0 || dq_fn[i].wait_us > dq_fn[best].wait_us))
				best = (int)i;
		if (best < 0)
			break;
		char name[64];
		dq_short_name(dq_fn[best].name, name, sizeof(name));
		n += snprintf(line + n, sizeof(line) - n, "%s%s %u (%u ms)", k ? ", " : " | waited for: ", name,
		              dq_fn[best].waits, dq_fn[best].wait_us / 1000);
		dq_fn[best].waits = 0;
		dq_fn[best].wait_us = 0;
	}
	log_printf("%s", line);
	for (uint32_t i = 0; i < dq_nfn; i++) {
		dq_fn[i].calls = 0;
		dq_fn[i].waits = 0;
		dq_fn[i].wait_us = 0;
	}
	memset(&ds, 0, sizeof(ds));
}

