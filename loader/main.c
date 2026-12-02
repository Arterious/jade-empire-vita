/* Start-up: clocks, checks, the four game libraries, the Android start-up
 * calls and the game thread. */
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
#include <psp2/touch.h>
#include <psp2/vshbridge.h>
#include <vitaGL.h>
#include <vitashark.h>

#include "apk.h"
#include "lang.h"
#include "bionic.h"
#include "clocks.h"
#include "config.h"
#include "replace.h"
#include "crash.h"
#include "fakejni.h"
#include "gamepatch.h"
#include "gl_glue.h"
#include "glthread.h"
#include "heap.h"
#include "d3dq.h"
#include "directcall.h"
#include "log.h"
#include "pacing.h"
#include "main.h"
#include "pf.h"
#include "plat.h"
#include "prof.h"
#include "so_util.h"
#include "usercfg.h"
#include "watchdog.h"
#include "shaderwarm.h"
#include "zahead.h"

/* newlib's heap: 240 MB of the extended memory partition (ATTRIBUTE2=12).
 * The game's own allocations come out of it through je_malloc. */
uint32_t _newlib_heap_size_user = 0x0F000000;

#define JADE_CLASS "com/aspyr/jadeempire/JADEEMPIRE"

/* The game's shader cache: ux0:data/shader_cache/<title id>-<tag>. */
#define SHADER_CACHE_TAG     "o2r"
#define SHADER_CACHE_VERSION 2

/* The four game libraries. libJadeEmpireCore.so is the game. */
so_module_t g_core;
static so_module_t g_obbvfs;
static so_module_t g_cxx;
static so_module_t g_iconv;

/* The game's entry point `name` (a JNI function), or NULL with a log line. */
void *main_entry_point(const char *name) {
	void *fn = so_symbol(&g_core, name);

	if (!fn)
		log_printf("[main] missing entry point %s", name);
	return fn;
}

/* "ux0:data/x" as the game sees it: "/data/x". */
void main_game_path(const char *vita_path, char out[0x200]) {
	const char *prefix = "";
	const char *colon = strchr(vita_path, ':');

	if (colon) {
		vita_path = colon + 1;
		if (*vita_path != '/')
			prefix = "/";
	}
	snprintf(out, 0x200, "%s%s", prefix, vita_path);
}

/* Looks for "<prefix>*.obb" in the folders the OBB files may be copied to. */
static int main_find_obb(const char *prefix, char out[0x200]) {
	static const char *const dirs[] = {
		"ux0:data/jadeempire",
		"ux0:data/jadeempire/obb",
		"ux0:data/jadeempire/com.aspyr.jadeempire",
	};

	for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		DIR *dir = opendir(dirs[i]);
		if (!dir)
			continue;
		struct dirent *ent;
		while ((ent = readdir(dir)) != NULL) {
			size_t len = strlen(ent->d_name);
			if (len > 4 && strncasecmp(ent->d_name, prefix, strlen(prefix)) == 0 &&
			    strcasecmp(ent->d_name + len - 4, ".obb") == 0) {
				snprintf(out, 0x200, "%s/%s", dirs[i], ent->d_name);
				closedir(dir);
				return 1;
			}
		}
		closedir(dir);
	}
	return 0;
}

/* Calls a JNI function of the game that takes no argument. */
void main_call_java(const char *name) {
	void (*fn)(void *, void *) = so_symbol(&g_core, name);

	if (!fn) {
		log_printf("[main] missing entry point %s", name);
		return;
	}
	log_printf("[main] -> %s", name);
	fn(jni_env(), jni_object(JADE_CLASS));
	log_printf("[main] <- %s", name);
}

/* The game asks to quit: tell its Java side a moment later, from a thread
 * of its own, so the game's own call returns first. */
static void main_quit_thread(void *name) {
	plat_sleep_us(300000);
	main_call_java(name);
}

void main_quit_async(void) {
	plat_thread_start("je_quit", main_quit_thread, "Java_com_aspyr_base_ASPYR_nativeQuitOk", 0x10000, 0);
}

void main_fatal_data(void) {
	log_fatal("The game could not access its data.\n\n"
	          "It stops like this when it cannot read the OBB files or write\n"
	          "into ux0:data/jadeempire/. Check that both OBB files are\n"
	          "complete copies. The last file it opened was:\n  %s", log_last_file());
}

/* The game thread: vitaGL, then SDL_main, which runs the game. */
static void *main_game_thread(void *arg) {
	(void)arg;
	int thid = plat_thread_id();

	log_printf("[main] game thread 0x%x", thid);
	wd_name_thread(thid, "game");
	if (cfg_get_int("PinThreads", 1) != 0)
		threads_pin_game(thid);

	plat_mem_report("before vitaGL");

	char title[0x10] = "JADE00001";
	char cache[0xa0];
	sceAppMgrAppParamGetString(0, 12, title, sizeof(title));
	snprintf(cache, sizeof(cache), "ux0:data/shader_cache/%s-%s", title, SHADER_CACHE_TAG);
	plat_mkdir("ux0:data/shader_cache");
	plat_mkdir(cache);
	vglSetShaderCachePath(cache);
	log_printf("[main] shader cache %s/v%d", cache, SHADER_CACHE_VERSION);

	vglSetupRuntimeShaderCompiler(SHARK_OPT_DEFAULT, 0, 0, 0);
	log_printf("[main] shader compiler: level %d, fast math %d, fast precision %d, fast int %d (cache \"%s\")",
	           SHARK_OPT_DEFAULT, 0, 0, 0, SHADER_CACHE_TAG);
	vglSetCircularPoolSize(0xc00000);
	vglSetupShaderPatcher(0x100000, 0x400000, 0x100000);

	screen_progress(8);
	log_stage("starting vitaGL");
	/* 0x200: a small immediate mode pool (glBegin/glEnd) for the HUD overlay
	 * (guicache.c); with 0 vitaGL has none and glVertex writes through NULL. */
	if (vglInitExtended(0x200, g_screen_w, g_screen_h, 0x3000000, 0))
		log_printf("[main] vitaGL lowered the resolution");
	log_printf("[main] display %d x %d", g_screen_w, g_screen_h);
	plat_mem_report("after vitaGL");
	gl_selftest();
	uint32_t vram = vglMemFree(VGL_MEM_VRAM);
	uint32_t ram = vglMemFree(VGL_MEM_RAM);
	uint32_t phycont = vglMemFree(VGL_MEM_PHYCONT);
	uint32_t cdlg = vglMemFree(VGL_MEM_BUDGET);
	log_printf("[main] vitaGL pools free: vram %u KB, ram %u KB, phycont %u KB, cdlg %u KB",
	           vram >> 10, ram >> 10, phycont >> 10, cdlg >> 10);
	gl_init_info();
	gt_init();
	pacing_init();

	int (*sdl_main)(void *, void *) = so_symbol(&g_core, "Java_org_libsdl_app_SDLActivity_nativeInit");
	if (!sdl_main)
		log_printf("[main] missing entry point %s", "Java_org_libsdl_app_SDLActivity_nativeInit");
	screen_progress(9);
	log_stage("game: SDL_main");
	int ret = sdl_main(jni_env(), jni_object("java/lang/Class"));
	log_printf("[main] <<< SDL_main returned %d", ret);
	log_flush();
	sceKernelExitProcess(0);
	return NULL;
}

/* One of the game libraries: where it goes in memory and where it comes from. */
typedef struct {
	so_module_t *module;
	const char *path;
	uint32_t addr;
} main_lib_t;

int main(void) {
	log_init();
	wd_start();
	prof_start();
	plat_mem_report("startup");
	screen_progress(0);
	screen_line("Jade Empire for PS Vita, loader " JE_VERSION "\n");

	/* Clocks: raised only when no overclocking plugin has raised them or is
	 * set up to (clocks.c). */
	clocks_setup();
	sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

	uint64_t module_info[1];
	if (_vshKernelSearchModuleByName("kubridge", module_info) < 0)
		log_fatal("kubridge.skprx is not installed.\n\n"
		          "Add ux0:tai/kubridge.skprx under *KERNEL in ux0:tai/config.txt and reboot.");
	if (!plat_exists("ur0:data/libshacccg.suprx") && !plat_exists("ur0:data/external/libshacccg.suprx"))
		log_fatal("libshacccg.suprx is missing from ur0:data/.\n\n"
		          "The game compiles its shaders at runtime and needs it.\n"
		          "Install it with the ShaRKBR33D or vita-shacccg-installer app.");

	screen_progress(1);
	log_stage("checking game files");
	plat_mkdir("ux0:data/jadeempire");
	plat_mkdir("ux0:data/jadeempire/files");
	plat_mkdir("ux0:data/jadeempire/files/logs");
	plat_mkdir("ux0:data/jadeempire/external");
	plat_mkdir("ux0:data/jadeempire/assets");

	/* The libraries come out of the APK on the first run. */
	char apk[0x200];
	char main_obb[0x200], patch_obb[0x200];
	int need_main = !main_find_obb("main.", main_obb);
	int need_patch = !main_find_obb("patch.", patch_obb);
	if ((!apk_libs_present() || need_main || need_patch) && apk_find(apk, sizeof(apk))) {
		screen_progress(2);
		screen_line("Preparing files from your APK (first run may take several minutes)...");
		log_printf("[main] extracting from %s", apk);
		if (apk_extract(apk, need_main, need_patch) < 0)
			log_fatal("APK import failed. Check free space and log.txt, or supply the original APK and separate OBB files.");
	}
	if (!apk_libs_present())
		log_fatal("The game libraries are missing.\n\n"
		          "Copy your Jade Empire APK (the .apk file) into\n"
		          "  ux0:data/jadeempire/\n"
		          "and start the game again. The libraries are extracted from it automatically.");

	if (!main_find_obb("main.", main_obb) || !main_find_obb("patch.", patch_obb))
		log_fatal("The game data (OBB files) is missing.\n\n"
		          "Copy both files from your Android device's\n"
		          "  Android/obb/com.aspyr.jadeempire/\n"
		          "folder into\n"
		          "  ux0:data/jadeempire/\n\n"
		          "  %s  (%u bytes)\n  %s  (%u bytes)",
		          OBB_MAIN_NAME, OBB_MAIN_SIZE, OBB_PATCH_NAME, OBB_PATCH_SIZE);

	int64_t main_size = plat_file_size(main_obb);
	int64_t patch_size = plat_file_size(patch_obb);
	log_printf("[main] main OBB  %s (%lld bytes)", main_obb, (long long)main_size);
	log_printf("[main] patch OBB %s (%lld bytes)", patch_obb, (long long)patch_size);
	/* Both are close to 2 GB: a copy that stopped early is far smaller. */
	if (main_size < OBB_MIN_SIZE || patch_size < OBB_MIN_SIZE)
		log_fatal("The OBB files look incomplete:\n  %s is %lld bytes\n  %s is %lld bytes\n\n"
		          "Both should be close to 2 GB (%u and %u bytes). Copy them again.",
		          main_obb, (long long)main_size, patch_obb, (long long)patch_size,
		          OBB_MAIN_SIZE, OBB_PATCH_SIZE);
	if (main_size != OBB_MAIN_SIZE || patch_size != OBB_PATCH_SIZE)
		log_printf("[main] WARNING: OBB sizes differ from version 1.0.0 (%u / %u); an incomplete copy will fail to mount",
		           OBB_MAIN_SIZE, OBB_PATCH_SIZE);

	screen_progress(3);
	log_stage("loading the game libraries");
	bionic_libc_init();
	bionic_stdio_init();

	/* One sorted table of everything the game may import from the loader. */
	int count = bionic_libc_override_count + bionic_stdio_override_count + bionic_pthread_override_count +
	            sdl_override_count + opensl_override_count + android_override_count;
	so_override_t *overrides = malloc(count * sizeof(so_override_t));
	so_override_t *dst = overrides;
	memcpy(dst, bionic_libc_overrides, bionic_libc_override_count * sizeof(so_override_t));
	dst += bionic_libc_override_count;
	memcpy(dst, bionic_stdio_overrides, bionic_stdio_override_count * sizeof(so_override_t));
	dst += bionic_stdio_override_count;
	memcpy(dst, bionic_pthread_overrides, bionic_pthread_override_count * sizeof(so_override_t));
	dst += bionic_pthread_override_count;
	memcpy(dst, sdl_overrides, sdl_override_count * sizeof(so_override_t));
	dst += sdl_override_count;
	memcpy(dst, opensl_overrides, opensl_override_count * sizeof(so_override_t));
	dst += opensl_override_count;
	memcpy(dst, android_overrides, android_override_count * sizeof(so_override_t));
	so_set_overrides(overrides, count);
	free(overrides);
	log_printf("[main] %d override symbols", count);

	/* Dependencies first: libc++, libiconv, libObbVfs, then the game. */
	const main_lib_t libs[] = {
		{ &g_cxx, "ux0:data/jadeempire/libc++_shared.so", LIBCXX_ADDR },
		{ &g_iconv, "ux0:data/jadeempire/libiconv.so", LIBICONV_ADDR },
		{ &g_obbvfs, "ux0:data/jadeempire/libObbVfs.so", LIBOBBVFS_ADDR },
		{ &g_core, "ux0:data/jadeempire/libJadeEmpireCore.so", LIBCORE_ADDR },
	};
	const int num_libs = sizeof(libs) / sizeof(libs[0]);
	for (int i = 0; i < num_libs; i++) {
		int err = so_load(libs[i].module, libs[i].path, libs[i].addr);
		if (err < 0)
			log_fatal("Could not load %s (error %d).\nIs kubridge installed, and is the file intact?",
			          libs[i].path, err);
	}
	screen_progress(4);
	int unresolved = 0;
	for (int i = 0; i < num_libs; i++)
		unresolved += so_link(libs[i].module);
	log_printf("[main] all modules linked, %d unresolved imports in total", unresolved);

	heap_hook_new();
	je_recover_saves(DATA_PATH "/external/jade empire/saves", 1);
	cfg_load();
	lang_init();
	heap_cache_init();
	/* vitaGL: indexed draws copy client vertex data from the lowest index used. */
	vgl_je_range_copy = cfg_get_int("VertexCopyRange", 1) != 0;
	/* vitaGL: client vertex data kept on the GPU across draws and frames. */
	vgl_je_vcache_on = cfg_get_int("VertexCache", 0) != 0;
	/* zlib: inflate in big pieces and ahead on a helper core, the saves' level. */
	zahead_init();
	/* shader warm up: the shader cache files used before, read into memory */
	shaderwarm_init();
	{
		/* what one clock reading costs (the [io] and profiler timings use it) */
		uint64_t t0 = plat_time_us(), t = t0;
		for (int i = 0; i < 1000; i++)
			t = plat_time_us();
		log_printf("[main] one clock reading takes about %u ns", (unsigned)(t - t0));
	}
	gamepatch_obbvfs(&g_obbvfs);
	gamepatch_install(&g_core);
	/* D3DThread: after every hook on the D3D layer, before the profiler and DirectCalls */
	d3dq_init(&g_core);
	if (cfg_get_int("ProfileMinutes", 0) > 0)
		pf_init(&g_core);
	/* after every import hook: the library's own calls learn to skip its PLT */
	dc_init(&g_core);
	crash_init();

	screen_progress(5);
	log_stage("running library constructors");
	so_run_ctors(&g_cxx);
	so_run_ctors(&g_iconv);
	so_run_ctors(&g_obbvfs);
	so_run_ctors(&g_core);
	jni_init();

	screen_progress(6);
	log_stage("Android startup calls");
	main_call_java("Java_com_aspyr_base_ASPYR_nativeCreateMutex");
	void (*load_asset_manager)(void *, void *, void *) = main_entry_point("Java_com_aspyr_base_ASPYR_loadAssetManager");
	if (load_asset_manager)
		load_asset_manager(jni_env(), jni_object(JADE_CLASS), jni_object("android/content/res/AssetManager"));
	main_call_java("Java_com_aspyr_base_ASPYR_nativeDeviceInfoLogging");

	/* The game opens its OBB files through the names it is given here. */
	void (*set_main_obb)(void *, void *, void *) = main_entry_point("Java_com_aspyr_base_ASPYR_mainObbFileName");
	void (*set_patch_obb)(void *, void *, void *) = main_entry_point("Java_com_aspyr_base_ASPYR_patchObbFileName");
	char game_path[0x200];
	main_game_path(main_obb, game_path);
	log_printf("[main] main OBB as the game sees it: %s", game_path);
	if (set_main_obb)
		set_main_obb(jni_env(), jni_object(JADE_CLASS), jni_new_string(game_path));
	main_game_path(patch_obb, game_path);
	log_printf("[main] patch OBB as the game sees it: %s", game_path);
	if (set_patch_obb)
		set_patch_obb(jni_env(), jni_object(JADE_CLASS), jni_new_string(game_path));
	main_call_java("Java_com_aspyr_base_ASPYR_nativeOnResume");
	main_call_java("Java_com_aspyr_base_ASPYR_nativeSoundOn");

	screen_progress(7);
	log_stage("starting the game thread");
	pthread_attr_t attr;
	pthread_t game_thread;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 0x400000);
	if (pthread_create(&game_thread, &attr, main_game_thread, NULL) != 0)
		log_fatal("could not start the game thread");
	for (;;)
		sceKernelDelayThread(1000000);
}
