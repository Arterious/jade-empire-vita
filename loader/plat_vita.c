/* The platform layer: the Vita system calls behind plat.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <zlib.h>
#include <pthread.h>
#include <psp2/apputil.h>
#include <psp2/audioout.h>
#include <psp2/ctrl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/system_param.h>
#include <kubridge.h>

#include "config.h"
#include "debugScreen.h"
#include "log.h"
#include "plat.h"
#include "replace.h"
#include "watchdog.h"

#define IO_FLAGS_APPEND  (SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND)
#define IO_FLAGS_TRUNC   (SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC)
#define IO_CHUNK         0x100000
#define TEXT_CHUNK       0x10000

#define MEMBLOCK_USER_RW 0x0C20D060
#define MEMBLOCK_USER_RX 0x0C20D050

#define PRIO_DEFAULT     0x10000100
#define PRIO_HIGH        0x100000E0       /* the user highest priority */
#define MIN_STACK        0x4000
#define LW_MUTEX_RECURSIVE 2

#define AUDIO_GRAIN      1024
#define AUDIO_FALLBACK_RATE 48000

extern uint32_t _newlib_heap_size_user;

static int screen_ready;
static int screen_disabled;
static int combo_held;
static int select_seen;
static int bgm_port_taken;                 /* only one BGM port exists */

/* ---- files ---- */

int plat_open_append(const char *path) {
	int fd = sceIoOpen(path, IO_FLAGS_APPEND, 0666);
	return fd < 0 ? -1 : fd;
}

int plat_write(int fd, const void *buf, uint32_t len) {
	if (fd < 0)
		return -1;
	return sceIoWrite(fd, buf, len);
}

void plat_sync(int fd) {
	if (fd >= 0)
		sceIoSyncByFd(fd, 0);
}

int plat_mkdir(const char *path) {
	return sceIoMkdir(path, 0777);
}

void plat_truncate(const char *path) {
	int fd = sceIoOpen(path, IO_FLAGS_TRUNC, 0666);
	if (fd >= 0)
		sceIoClose(fd);
}

int plat_rename_over(const char *from, const char *to) {
	return je_replace_file(from, to) == 0;
}

void plat_delete_file(const char *path) {
	sceIoRemove(path);
}

int plat_exists(const char *path) {
	SceIoStat st;
	return sceIoGetstat(path, &st) >= 0;
}

int64_t plat_file_size(const char *path) {
	SceIoStat st;
	if (sceIoGetstat(path, &st) < 0)
		return -1;
	return st.st_size;
}

void *plat_read_file(const char *path, uint32_t *size) {
	int fd = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0)
		return NULL;
	SceOff len = sceIoLseek(fd, 0, SCE_SEEK_END);
	if (len < 0 || (uint64_t)len >= SIZE_MAX || sceIoLseek(fd, 0, SCE_SEEK_SET) < 0) {
		sceIoClose(fd);
		return NULL;
	}
	uint8_t *buf = malloc((size_t)len + 1);
	if (!buf) {
		sceIoClose(fd);
		return NULL;
	}
	SceOff done = 0;
	while (done < len) {
		SceOff left = len - done;
		int n = sceIoRead(fd, buf + done, left < IO_CHUNK ? (SceSize)left : IO_CHUNK);
		if (n <= 0)
			break;
		done += n;
	}
	sceIoClose(fd);
	if (done != len) {
		free(buf);
		return NULL;
	}
	buf[len] = 0;
	if (size)
		*size = (uint32_t)len;
	return buf;
}

int plat_write_file(const char *path, const void *buf, uint32_t len) {
	int fd = sceIoOpen(path, IO_FLAGS_TRUNC, 0666);
	if (fd < 0)
		return -1;
	uint32_t done = 0;
	while (done < len) {
		uint32_t n = len - done;
		if (n > IO_CHUNK)
			n = IO_CHUNK;
		int w = sceIoWrite(fd, (const uint8_t *)buf + done, n);
		if (w <= 0)
			break;
		done += w;
	}
	int synced = done == len && sceIoSyncByFd(fd, 0) >= 0;
	int closed = sceIoClose(fd);
	return synced && closed >= 0 ? 0 : -1;
}

/* ---- locks and threads ---- */

int plat_mutex_init(plat_mutex_t *m, const char *name) {
	int r = sceKernelCreateLwMutex(&m->work, name, LW_MUTEX_RECURSIVE, 0, NULL);
	m->ok = r >= 0;
	return r >> 31;
}

void plat_mutex_lock(plat_mutex_t *m) {
	if (m->ok)
		sceKernelLockLwMutex(&m->work, 1, NULL);
}

void plat_mutex_unlock(plat_mutex_t *m) {
	if (m->ok)
		sceKernelUnlockLwMutex(&m->work, 1);
}

/* The thread's entry: argp holds { function, argument }. */
static int thread_trampoline(SceSize args, void *argp) {
	void **p = argp;
	((void (*)(void *))p[0])(p[1]);
	sceKernelExitDeleteThread(0);
	return 0;
}

int plat_thread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio) {
	if (stack < MIN_STACK)
		stack = MIN_STACK;
	SceUID thid = wd_create_thread(name, thread_trampoline, high_prio ? PRIO_HIGH : PRIO_DEFAULT,
	                               stack, 0, 0, NULL);
	if (thid < 0)
		return -1;
	void *argp[2] = { (void *)entry, arg };
	return sceKernelStartThread(thid, sizeof(argp), argp) >> 31;
}

typedef struct {
	void (*entry)(void *);
	void *arg;
	int prio;
} pthread_start_t;

static void *pthread_trampoline(void *p) {
	pthread_start_t s = *(pthread_start_t *)p;
	free(p);
	/* the priority asked for, whatever pthread made of it */
	sceKernelChangeThreadPriority(sceKernelGetThreadId(), s.prio);
	s.entry(s.arg);
	return NULL;
}

int plat_pthread_start(const char *name, void (*entry)(void *), void *arg, uint32_t stack, int high_prio) {
	pthread_start_t *s = malloc(sizeof(*s));
	if (s == NULL)
		return -1;
	s->entry = entry;
	s->arg = arg;
	s->prio = high_prio ? PRIO_HIGH : PRIO_DEFAULT;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, stack < MIN_STACK ? MIN_STACK : stack);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	pthread_t t;
	wd_name_next_thread(name, s->prio);
	int r = pthread_create(&t, &a, pthread_trampoline, s);
	wd_name_next_thread(NULL, 0);
	pthread_attr_destroy(&a);
	if (r != 0) {
		free(s);
		return -1;
	}
	return 0;
}

int plat_trial_found(const char *path) {
	uint32_t size = 0;
	char *s = plat_read_file(path, &size);
	if (s == NULL)
		return 0;
	int mine = size == strlen(JE_VERSION) && memcmp(s, JE_VERSION, size) == 0;
	free(s);
	plat_delete_file(path);
	if (!mine)
		log_printf("[trial] %s was left by another loader version: ignored", path);
	return mine;
}

int plat_trial_begin(const char *path) {
	return plat_write_file(path, JE_VERSION, strlen(JE_VERSION));
}

int plat_signal_init(plat_signal_t *s, const char *name) {
	int id = sceKernelCreateSema(name, 0, 0, 1, NULL);
	if (id < 0) {
		s->id = 0;
		return -1;
	}
	s->id = id;
	return 0;
}

void plat_signal_raise(plat_signal_t *s) {
	if (s->id > 0)
		sceKernelSignalSema(s->id, 1);    /* fails harmlessly when one is pending */
}

void plat_signal_wait(plat_signal_t *s, uint32_t timeout_us) {
	if (s->id > 0) {
		SceUInt t = timeout_us;
		sceKernelWaitSema(s->id, 1, &t);
	} else {
		sceKernelDelayThread(timeout_us);
	}
}

void plat_sleep_us(uint32_t us) {
	sceKernelDelayThread(us);
}

uint64_t plat_time_us(void) {
	return sceKernelGetProcessTimeWide();
}

int plat_thread_id(void) {
	return sceKernelGetThreadId();
}

/* ---- memory ---- */

void *plat_alloc_block(const char *name, uintptr_t addr, uint32_t size, int exec, int *uid) {
	size = (size + 0xfff) & ~0xfffu;
	SceKernelAllocMemBlockKernelOpt opt;
	memset(&opt, 0, sizeof(opt));
	opt.size = sizeof(opt);
	SceKernelAllocMemBlockKernelOpt *popt = NULL;
	if (addr) {
		opt.attr = KU_KERNEL_MEM_COMMIT_ATTR_HAS_BASE;
		opt.field_C = addr;                       /* the requested base address */
		popt = &opt;
	}
	SceUID blk = kuKernelAllocMemBlock(name, exec ? MEMBLOCK_USER_RX : MEMBLOCK_USER_RW, size, popt);
	if (blk < 0) {
		log_printf("[mem] %s: %s memory block of %u KB at 0x%08x refused (0x%08x)",
		           name, exec ? "code" : "data", size >> 10, (unsigned)addr, blk);
		return NULL;
	}
	void *base = NULL;
	sceKernelGetMemBlockBase(blk, &base);
	if (uid)
		*uid = blk;
	return base;
}

void plat_text_write(void *dst, const void *src, uint32_t len) {
	while (len) {
		uint32_t n = len > TEXT_CHUNK ? TEXT_CHUNK : len;
		kuKernelCpuUnrestrictedMemcpy(dst, src, n);
		len -= n;
		dst = (uint8_t *)dst + n;
		src = (const uint8_t *)src + n;
	}
}

void plat_flush_caches(const void *p, uint32_t len) {
	kuKernelFlushCaches(p, len);
}

void plat_mem_report(const char *tag) {
	SceKernelFreeMemorySizeInfo info;
	memset(&info, 0, sizeof(info));
	info.size = sizeof(info);
	sceKernelGetFreeMemorySize(&info);
	struct mallinfo mi = mallinfo();
	log_printf("[mem] %s: free user %u KB, cdram %u KB, phycont %u KB | newlib heap %u KB used, %u KB free, %u KB never touched",
	           tag, info.size_user >> 10, info.size_cdram >> 10, info.size_phycont >> 10,
	           (unsigned)mi.uordblks >> 10, (unsigned)mi.fordblks >> 10,
	           (_newlib_heap_size_user - (unsigned)mi.arena) >> 10);
}

/* ---- debugging ---- */

void plat_debug_print(const char *line) {
	sceClibPrintf("%s", line);
}

int plat_combo_pressed(void) {
	SceCtrlData pad;
	if (sceCtrlPeekBufferPositive(0, &pad, 1) < 0)
		return 0;
	if ((pad.buttons & (SCE_CTRL_LTRIGGER | SCE_CTRL_L1)) && (pad.buttons & (SCE_CTRL_RTRIGGER | SCE_CTRL_R1)) &&
	    (pad.buttons & SCE_CTRL_DOWN)) {
		int fresh = !combo_held;
		combo_held = 1;
		return fresh;
	}
	combo_held = 0;
	return 0;
}

int plat_select_seen(void) {
	SceCtrlData pad;
	if (!select_seen && sceCtrlPeekBufferPositive(0, &pad, 1) >= 0 && (pad.buttons & SCE_CTRL_SELECT))
		select_seen = 1;
	return select_seen;
}

/* Polls SELECT while the language hint is up, so a short press counts. */
static volatile int select_watching;

static void select_watch(void *arg) {
	(void)arg;
	while (select_watching && !plat_select_seen())
		sceKernelDelayThread(20000);
}

static void screen_redraw(void);
static int hint_shown;

int plat_select_done(void) {
	select_watching = 0;
	int seen = plat_select_seen();
	if (hint_shown && !seen)
		screen_redraw();
	hint_shown = 0;
	return seen;
}

/* ---- the start-up screen ---- */

/* The debug screen at twice the font size, set up on first use. */
static int screen_init(void) {
	if (screen_ready)
		return 1;
	if (psvDebugScreenInit() < 0)
		return 0;
	PsvDebugScreenFont *big = psvDebugScreenScaleFont2x(psvDebugScreenGetFont());
	if (big)
		psvDebugScreenSetFont(big);
	screen_ready = 1;
	return 1;
}

extern void *psvDebugScreenPixels(void);
static gzFile splash;
static int last_stage = -1;
static int hint_drawn;
static int enter_is_circle(void);

void screen_progress(unsigned stage) {
	if (screen_disabled || stage > 10 || (int)stage <= last_stage || !screen_init()) return;
	uint32_t *pixels = psvDebugScreenPixels();
	if (last_stage < 0) {
		splash = gzopen("app0:assets/loading.gz", "rb");
		if (splash && gzread(splash, pixels, 960*544*4) != 960*544*4) {
			gzclose(splash);
			splash = NULL;
		}
	}
	/* The optional APK import stage can be skipped. Advance past its caption. */
	while (splash && last_stage < (int)stage) {
		last_stage++;
		uint32_t row[440];
		for (int y = 474; y < 530; ++y) {
			if (gzread(splash, row, sizeof(row)) != sizeof(row)) {
				gzclose(splash);
				splash = NULL;
				break;
			}
			if (last_stage == (int)stage)
				memcpy(pixels + y * 960 + 260, row, sizeof(row));
		}
	}
	if (!splash) {
		if (last_stage < 0) psvDebugScreenPrintf("Loading Jade Empire...");
		last_stage = stage;
	}
	if (!hint_drawn) {
		/* centred, clear of FPS counters at the top */
		static const char hint[] = "Press SELECT to change the language";
		int x = (960 - (int)(sizeof(hint) - 1) * 16) / 2, y = 544 / 2 - 8;
		psvDebugScreenSetCoordsXY(&x, &y);
		psvDebugScreenPrintf("\e[0m\e[37m%s\e[0m", hint);
		hint_drawn = 1;
		hint_shown = 1;
		select_watching = 1;
		if (plat_thread_start("je_select", select_watch, NULL, 0x2000, 0) < 0)
			select_watching = 0;
	}
	plat_select_seen();
}

/* Redraws the splash and the current caption without the hint. */
static void screen_redraw(void) {
	int stage = last_stage;
	if (splash)
		gzclose(splash);
	splash = NULL;
	last_stage = -1;
	hint_drawn = 1;
	psvDebugScreenPrintf("\e[0m\e[2J\e[1;1H");
	if (stage >= 0)
		screen_progress((unsigned)stage);
}

static uint32_t menu_buttons(void) {
	SceCtrlData pad;
	if (sceCtrlPeekBufferPositive(0, &pad, 1) < 0)
		return 0;
	return pad.buttons;
}

int screen_menu(const char *title, const char *const *items, int count, int selected) {
	if (screen_disabled || count <= 0 || !screen_init())
		return -1;
	uint32_t ok = enter_is_circle() ? SCE_CTRL_CIRCLE : SCE_CTRL_CROSS;
	uint32_t back = ok == SCE_CTRL_CROSS ? SCE_CTRL_CIRCLE : SCE_CTRL_CROSS;
	const char *ok_name = ok == SCE_CTRL_CROSS ? "Cross" : "Circle";
	const char *back_name = ok == SCE_CTRL_CROSS ? "Circle" : "Cross";
	if (selected < 0 || selected >= count)
		selected = 0;

	/* wait for SELECT to be released */
	for (int i = 0; i < 300 && menu_buttons() != 0; i++)
		sceKernelDelayThread(10000);

	int result = -1, drawn = -1;
	uint32_t prev = 0xffffffffu;
	for (;;) {
		if (drawn != selected) {
			psvDebugScreenPrintf("\e[0m\e[2J\e[1;1H\n  \e[33;1m%s\e[0m\n\n", title);
			for (int i = 0; i < count; i++)
				psvDebugScreenPrintf(i == selected ? "  \e[30;47m > %s \e[0m\n" : "    %s\n", items[i]);
			psvDebugScreenPrintf("\n  \e[37;2mUp/Down: choose   %s: confirm   %s: keep the current one\e[0m\n",
			                     ok_name, back_name);
			drawn = selected;
		}
		uint32_t now = menu_buttons();
		uint32_t pressed = now & ~prev;
		prev = now;
		if (pressed & SCE_CTRL_UP)
			selected = (selected + count - 1) % count;
		else if (pressed & SCE_CTRL_DOWN)
			selected = (selected + 1) % count;
		else if (pressed & (ok | SCE_CTRL_START)) {
			result = selected;
			break;
		} else if (pressed & back)
			break;
		sceKernelDelayThread(16000);
	}
	screen_redraw();
	return result;
}

void screen_off(void) {
	if (splash) gzclose(splash);
	splash = NULL;
	screen_disabled = 1;
}

void screen_line(const char *text) { (void)text; }
void screen_status(const char *text) { (void)text; }
void screen_stage(const char *text) { (void)text; }

void screen_fatal(const char *message) {
	if (screen_disabled)
		sceKernelDelayThread(100000);      /* let the game's last frame go by */
	if (!screen_init()) {
		for (;;)
			sceKernelDelayThread(1000000);
	}
	psvDebugScreenShow();                      /* the game may have replaced the framebuffer */
	psvDebugScreenPrintf("\e[0m\e[2J\e[1;1H");
	psvDebugScreenPrintf("\e[31;1mJade Empire could not start:\e[0m\n\n%s\n\n", message);
	psvDebugScreenPrintf("Details are in " LOG_PATH "\nPress START to exit.\n");
	SceCtrlData pad;
	do {
		sceCtrlPeekBufferPositive(0, &pad, 1);
		if (pad.buttons & SCE_CTRL_START)
			break;
		sceKernelDelayThread(16000);
	} while (1);
	sceKernelExitProcess(0);
	for (;;)
		;
}

/* ---- audio ports ---- */

int plat_audio_grain(void) {
	return AUDIO_GRAIN;
}

int plat_audio_open(int rate, int *actual_rate) {
	int port;
	if (!bgm_port_taken &&
	    (rate == 8000 || rate == 11025 || rate == 12000 || rate == 16000 || rate == 22050 ||
	     rate == 24000 || rate == 32000 || rate == 44100 || rate == 48000)) {
		port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, AUDIO_GRAIN, rate, SCE_AUDIO_OUT_MODE_STEREO);
		if (port >= 0) {
			bgm_port_taken = 1;
			*actual_rate = rate;
			return port;
		}
	}
	port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, AUDIO_GRAIN, AUDIO_FALLBACK_RATE,
	                           SCE_AUDIO_OUT_MODE_STEREO);
	*actual_rate = AUDIO_FALLBACK_RATE;
	return port;
}

int plat_audio_output(int port, const void *samples) {
	return sceAudioOutOutput(port, samples);
}

void plat_audio_volume(int port, float volume) {
	if (port < 0)
		return;
	int fixed = 0;
	if (!(volume < 0.0f)) {
		float v = volume > 1.0f ? 1.0f : volume;
		fixed = (int)(v * 32768.0f);
	}
	int vol[2] = { fixed, fixed };
	sceAudioOutSetVolume(port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vol);
}

void plat_audio_close(int port) {
	sceAudioOutReleasePort(port);
}

/* ---- system ---- */

static int apputil_ready;

static void apputil_init(void) {
	if (apputil_ready)
		return;
	/* fails harmlessly if another module already initialised it */
	SceAppUtilInitParam init;
	SceAppUtilBootParam boot;
	memset(&init, 0, sizeof(init));
	memset(&boot, 0, sizeof(boot));
	int ret = sceAppUtilInit(&init, &boot);
	if (ret < 0)
		log_printf("[lang] sceAppUtilInit 0x%08x (already initialised?)", (unsigned)ret);
	apputil_ready = 1;
}

int plat_system_language(void) {
	apputil_init();
	int lang = -1;
	int err = sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang);
	if (err < 0) {
		log_printf("[lang] system language could not be read (0x%08x)", (unsigned)err);
		return -1;
	}
	return lang;
}

/* Circle confirms on Japanese and Asian consoles. */
static int enter_is_circle(void) {
	apputil_init();
	int button = SCE_SYSTEM_PARAM_ENTER_BUTTON_CROSS;
	if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, &button) < 0)
		return 0;
	return button == SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE;
}
