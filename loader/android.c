/* Android NDK pieces: assets from ux0:data/jadeempire/assets, and dlopen /
 * dlsym over the loaded modules, the override table and the GL functions. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bionic.h"
#include "log.h"
#include "so_util.h"
#include "gl_glue.h"

/* ---- assets ---- */

typedef struct {
	FILE *f;
	int length;
	char name[128];
} je_asset_t;

static int asset_manager;
static unsigned asset_logged;

static void *je_AAssetManager_fromJava(void *env, void *obj) {
	(void)env; (void)obj;
	return &asset_manager;
}

static je_asset_t *je_AAssetManager_open(void *mgr, const char *name, int mode) {
	(void)mgr; (void)mode;
	char path[512];
	snprintf(path, sizeof(path), "ux0:data/jadeempire/assets/%s", name);
	FILE *f = fopen(path, "rb");
	if (asset_logged++ < 100 || (asset_logged - 1) % 1024 == 0)
		log_printf("[asset] open(\"%s\") -> %s", name, f ? "ok" : "not an asset");
	if (!f)
		return NULL;
	je_asset_t *a = calloc(1, sizeof(*a));
	a->f = f;
	fseek(f, 0, SEEK_END);
	a->length = ftell(f);
	fseek(f, 0, SEEK_SET);
	snprintf(a->name, sizeof(a->name), "%s", name);
	return a;
}

static int je_AAsset_read(je_asset_t *a, void *buf, size_t n) {
	if (!a)
		return -1;
	return fread(buf, 1, n, a->f);
}

static long je_AAsset_seek(je_asset_t *a, long off, int whence) {
	if (!a)
		return -1;
	if (fseek(a->f, off, whence) != 0)
		return -1;
	return ftell(a->f);
}

static long je_AAsset_getLength(je_asset_t *a) {
	return a ? a->length : 0;
}

static long je_AAsset_getRemainingLength(je_asset_t *a) {
	if (!a)
		return 0;
	return a->length - ftell(a->f);
}

static void je_AAsset_close(je_asset_t *a) {
	if (!a)
		return;
	fclose(a->f);
	free(a);
}

/* ---- dlopen / dlsym ---- */

static const char *const system_libs[] = {
	"libc.so", "libm.so", "libdl.so", "liblog.so", "libstdc++.so", "libandroid.so",
	"libGLESv1_CM.so", "libGLESv2.so", "libGLESv3.so", "libEGL.so", "libOpenSLES.so", "libz.so",
};
#define NUM_SYSTEM_LIBS 12
static int system_handles[NUM_SYSTEM_LIBS];
static unsigned dlsym_logged;

void *je_dlopen(const char *path, int flags) {
	(void)flags;
	if (!path)
		return &system_handles[0];
	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	for (so_module_t *m = so_first(); m; m = m->next) {
		if (strcmp(m->soname, base) == 0 || strcmp(m->name, base) == 0) {
			log_printf("[dl] dlopen(\"%s\") -> module %s", path, m->soname);
			return m;
		}
	}
	for (int i = 0; i < NUM_SYSTEM_LIBS; i++) {
		if (strcmp(system_libs[i], base) == 0) {
			log_printf("[dl] dlopen(\"%s\") -> system library", path);
			return &system_handles[i];
		}
	}
	log_printf("[dl] dlopen(\"%s\") -> NULL (not available)", path);
	return NULL;
}

void *je_dlsym(void *handle, const char *name) {
	if (!name)
		return NULL;
	int gl_lib = 0;
	for (int i = 0; i < NUM_SYSTEM_LIBS; i++)
		if (handle == &system_handles[i] && strstr(system_libs[i], "GL"))
			gl_lib = 1;
	if (gl_lib || (name[0] == 'g' && name[1] == 'l') || (name[0] == 'e' && name[1] == 'g' && name[2] == 'l')) {
		void *p = gl_get_proc_address(name);
		if (p)
			return p;
	}
	void *p = NULL;
	so_module_t *m;
	for (m = so_first(); m; m = m->next)
		if (handle == m)
			break;
	if (m) {
		p = so_symbol(m, name);
	} else {
		p = so_find_override(name);
		if (!p)
			p = so_symbol_any(name);
	}
	if (dlsym_logged++ < 300 || (dlsym_logged - 1) % 1024 == 0)
		log_printf("[dl] dlsym(%p, \"%s\") -> %p", handle, name, p);
	return p;
}

const so_override_t android_overrides[] = {
#include "tables/android.inc"
};
const int android_override_count = sizeof(android_overrides) / sizeof(android_overrides[0]);
