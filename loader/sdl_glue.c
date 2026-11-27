#include <SDL2/SDL.h>
#include <psp2/kernel/threadmgr.h>
#include <vitaGL.h>

#include "bionic.h"
#include "d3dq.h"
#include "fakejni.h"
#include "gamepatch.h"
#include "gl_glue.h"
#include "glthread.h"
#include "input.h"
#include "log.h"
#include "pacing.h"
#include "plat.h"
#include "prof.h"
#include "so_util.h"
#include "usercfg.h"
#include "vbgpu.h"

/* The window and context the game made, the swaps counted so far and the
 * rate limits of the log lines. */
static SDL_Window *game_window;
static SDL_GLContext game_context;
static unsigned swap_count;
static unsigned swap_mismatches;
static int make_current_calls;
static int trigger_log_count;

/* The first presented frame is announced on the screen and in the stages. */
static int first_frame_pending = 1;

/* SDL_Init sets these from the render resolution: the game imports them as
 * the size of its buffers. */
int je_g_SDL_BufferGeometry_w = 960;
int je_g_SDL_BufferGeometry_h = 544;

/* MenuTriggers from settings.ini: -1 until first asked. */
static int menu_triggers = -1;

static const char *je_SDL_AndroidGetInternalStoragePath(void) {
	return "/data/jadeempire/files";
}

static const char *je_SDL_AndroidGetExternalStoragePath(void) {
	return "/data/jadeempire/external";
}

static int je_SDL_NumAccelerometers(void) {
	return 0;
}

static SDL_Window *je_SDL_GL_GetCurrentWindow(void) {
	return game_window;
}

static SDL_GLContext je_SDL_GL_GetCurrentContext(void) {
	return game_context;
}

/* The game sees the render resolution as the size of the display. */
static void je_SDL_GL_GetDrawableSize(SDL_Window *window, int *w, int *h) {
	SDL_GL_GetDrawableSize(window, w, h);
	if (w)
		*w = g_screen_w;
	if (h)
		*h = g_screen_h;
}

static void je_SDL_GetWindowSize(SDL_Window *window, int *w, int *h) {
	SDL_GetWindowSize(window, w, h);
	if (w)
		*w = g_screen_w;
	if (h)
		*h = g_screen_h;
}

static int je_SDL_ShowMessageBox(const SDL_MessageBoxData *data, int *buttonid) {
	const char *title = (data && data->title) ? data->title : "";
	const char *message = (data && data->message) ? data->message : "";

	log_printf("[sdl] MESSAGE BOX: %s: %s", title, message);
	if (buttonid)
		*buttonid = (data && data->numbuttons > 0) ? data->buttons[0].buttonid : -1;
	return 0;
}

static void je_SDL_Android_Init(void) {
	log_printf("[sdl] SDL_Android_Init");
}

static int je_SDL_GL_SetSwapInterval(int interval) {
	const char *how = "off";

	if (interval != 0) {
		interval = cfg_get_int("VSync", 1);
		how = "off (settings.ini)";
		if (interval != 0) {
			interval = 1;
			how = "on";
		}
	}
	if (pacing_on())
		how = "on, every second refresh (FramePacing=1)";
	log_printf("[sdl] SDL_GL_SetSwapInterval(%d): vsync %s", interval, how);
	gt_sync_loader("swap interval");
	vglWaitVblankStart(interval);
	pacing_vsync(interval);
	return 0;
}

static void je_SDL_GL_DeleteContext(SDL_GLContext context) {
	log_printf("[sdl] SDL_GL_DeleteContext(%p) on thread 0x%x: kept (vitaGL has one context)",
	           context, sceKernelGetThreadId());
	gt_sync_loader("context");
	glFinish();
}

static SDL_GameController *je_SDL_GameControllerOpen(int index) {
	SDL_GameController *pad = SDL_GameControllerOpen(index);
	const char *what = pad ? SDL_GameControllerName(pad) : SDL_GetError();

	log_printf("[sdl] SDL_GameControllerOpen(%d) -> %p (%s)", index, pad, what);
	return pad;
}

static void je_SDL_Quit(void) {
	log_printf("[sdl] SDL_Quit");
	SDL_Quit();
}

static SDL_RWops *je_SDL_RWFromFile(const char *file, const char *mode) {
	char path[0x400];

	bionic_map_path(file, path, sizeof(path));
	SDL_RWops *rw = SDL_RWFromFile(path, mode);
	log_printf("[sdl] SDL_RWFromFile(\"%s\") -> %p", file ? file : "", rw);
	return rw;
}

static SDL_bool je_SDL_SetHint(const char *name, const char *value) {
	log_printf("[sdl] SDL_SetHint(%s, %.200s)", name ? name : "", value ? value : "");
	return SDL_SetHint(name, value);
}

static void gl_frame_end_job(void *arg) {
	(void)arg;
	gl_frame_end();
}

/* D3DThread (d3dq.c): the game thread's part of a frame's end, once the GL
 * thread has the frame's Present. */
void sdl_d3d_presented(void) {
	swap_count++;
	/* FramePacing: until the frame before this one is on screen */
	pacing_after_swap();
	prof_frame();
	input_first_frame();
}

static void je_SDL_GL_SwapWindow(SDL_Window *window) {
	if (gt_d3d && gt_render_thread()) {

		gt_cur_fn = GT_FN_CALL;
		vbgpu_before_swap();
		gt_cur_fn = GT_FN_SWAP;
		vglSwapBuffers(GL_FALSE);
		gt_cur_fn = GT_FN_CALL;
		gl_frame_end();
		d3dq_gl_frame();
		gt_d3d_swapped();
		gt_cur_fn = GT_FN_D3D;
		return;
	}
	swap_count++;
	if (first_frame_pending) {
		log_stage("game: presenting the first frame");
		screen_progress(10);
		screen_off();
	}

	SDL_Window *current = SDL_GL_GetCurrentWindow();
	if (swap_count < 3 ||
	    ((window != game_window || current != window) && swap_mismatches++ < 4))
		log_printf("[sdl] swap %u: window %p (game window %p, SDL current %p) thread 0x%x",
		           swap_count, window, game_window, current, sceKernelGetThreadId());

	uint8_t phase = g_phase;
	g_phase = PH_SWAP;
	if (gt_on) {
		vbgpu_before_swap();
		gt_swap();
	} else {
		vglSwapBuffers(GL_FALSE);
	}
	g_phase = phase;
	/* FramePacing: until the frame before this one is on screen */
	pacing_after_swap();

	if (first_frame_pending) {
		first_frame_pending = 0;
		log_stage("game: first frame presented");
	}
	prof_frame();
	if (gt_d3d)
		gt_call(gl_frame_end_job, NULL);   /* the GL thread's frame end, in order */
	else
		gl_frame_end();
	input_first_frame();
	if (gt_cfg && !gt_on)
		gt_start();      /* from the next frame on, after the first one went the old way */
	d3dq_frame();        /* D3DThread: the layer goes to the GL thread once it runs */
}

static void *je_SDL_GL_GetProcAddress(const char *name) {
	return gl_get_proc_address(name);
}

static int je_SDL_GL_SetAttribute(SDL_GLattr attr, int value) {
	int ret = SDL_GL_SetAttribute(attr, value);

	log_printf("[sdl] SDL_GL_SetAttribute(%d, %d) -> %d", attr, value, ret);
	return ret;
}

static SDL_GLContext je_SDL_GL_CreateContext(SDL_Window *window) {
	log_stage("game: SDL_GL_CreateContext");
	SDL_GLContext context = SDL_GL_CreateContext(window);
	int thid = sceKernelGetThreadId();

	if (!context) {
		log_printf("[sdl] SDL_GL_CreateContext(%p) -> %p on thread 0x%x %s", window, NULL, thid, SDL_GetError());
		return NULL;
	}
	log_printf("[sdl] SDL_GL_CreateContext(%p) -> %p on thread 0x%x %s", window, context, thid, "");
	game_context = context;
	if (window)
		game_window = window;
	return context;
}

static SDL_Window *je_SDL_CreateWindow(const char *title, int x, int y, int w, int h, Uint32 flags) {
	log_stage("game: SDL_CreateWindow");
	SDL_Window *window = SDL_CreateWindow(title, x, y, w, h, flags);

	if (!title)
		title = "";
	if (!window) {
		log_printf("[sdl] SDL_CreateWindow(\"%s\", %dx%d, flags 0x%x) -> %p %s", title, w, h, flags, NULL, SDL_GetError());
		return NULL;
	}
	log_printf("[sdl] SDL_CreateWindow(\"%s\", %dx%d, flags 0x%x) -> %p %s", title, w, h, flags, window, "");
	game_window = window;
	return window;
}

static int je_SDL_Init(Uint32 flags) {
	SDL_setenv("VITA_DISABLE_TOUCH_BACK", "1", 1);
	je_g_SDL_BufferGeometry_w = g_screen_w;
	je_g_SDL_BufferGeometry_h = g_screen_h;
	log_stage("game: SDL_Init(0x%x)", flags);
	int ret = SDL_Init(flags);
	log_printf("[sdl] SDL_Init(0x%x) -> %d %s", flags, ret, ret != 0 ? SDL_GetError() : "");
	return ret;
}

static void *je_Android_JNI_GetEnv(void) {
	return jni_env();
}

/* The display is the render resolution too. */
static int je_SDL_GetDisplayBounds(int index, SDL_Rect *rect) {
	int ret = SDL_GetDisplayBounds(index, rect);

	if (rect && ret == 0) {
		rect->x = 0;
		rect->y = 0;
		rect->w = g_screen_w;
		rect->h = g_screen_h;
	}
	return ret;
}

static int je_SDL_GetDisplayMode(int display, int mode_index, SDL_DisplayMode *mode) {
	int ret = SDL_GetDisplayMode(display, mode_index, mode);

	if (ret == 0 && mode) {
		mode->w = g_screen_w;
		mode->h = g_screen_h;
	}
	return ret;
}

static int je_SDL_GetDesktopDisplayMode(int display, SDL_DisplayMode *mode) {
	int ret = SDL_GetDesktopDisplayMode(display, mode);

	if (ret == 0 && mode) {
		mode->w = g_screen_w;
		mode->h = g_screen_h;
	}
	return ret;
}

static int je_SDL_GetCurrentDisplayMode(int display, SDL_DisplayMode *mode) {
	int ret = SDL_GetCurrentDisplayMode(display, mode);

	if (ret == 0 && mode) {
		mode->w = g_screen_w;
		mode->h = g_screen_h;
	}
	return ret;
}

static int je_SDL_GL_MakeCurrent(SDL_Window *window, SDL_GLContext context) {
	if (make_current_calls++ < 16)
		log_printf("[sdl] SDL_GL_MakeCurrent(%p, %p) on thread 0x%x", window, context, sceKernelGetThreadId());
	return 0;
}

/* MenuTriggers: L and R act as the game's left and right triggers while a
 * menu is open (input kinds 2 and 3) instead of chi heal and chi strike. */
static int sdl_menu_triggers(void) {
	if (menu_triggers < 0) {
		menu_triggers = cfg_get_int("MenuTriggers", 1);
		const char *how = "off (settings.ini)";
		if (menu_triggers != 0) {
			menu_triggers = 1;
			how = "on";
		}
		log_printf("[input] L and R as triggers in menus and the minigame: %s", how);
	}
	if (!menu_triggers)
		return 0;
	int kind = gp_input_kind();
	return (unsigned)(kind - 2) < 2;
}

static Uint8 je_SDL_GameControllerGetButton(SDL_GameController *pad, SDL_GameControllerButton button) {
	/* Menu directions are reported through the left axes only. */
	if (button >= SDL_CONTROLLER_BUTTON_DPAD_UP && button <= SDL_CONTROLLER_BUTTON_DPAD_RIGHT &&
	    gp_input_kind() == INPUT_MENU)
		return 0;
	/* The shoulder buttons are hidden from the game when they are triggers. */
	if ((uint8_t)(button - SDL_CONTROLLER_BUTTON_LEFTSHOULDER) < 2 && sdl_menu_triggers())
		return 0;
	return SDL_GameControllerGetButton(pad, button);
}

static Sint16 je_SDL_GameControllerGetAxis(SDL_GameController *pad, SDL_GameControllerAxis axis) {
	if ((axis == SDL_CONTROLLER_AXIS_RIGHTX || axis == SDL_CONTROLLER_AXIS_RIGHTY) && gp_input_kind() == INPUT_MENU)
		return 0;
	if ((axis == SDL_CONTROLLER_AXIS_LEFTX || axis == SDL_CONTROLLER_AXIS_LEFTY) &&
	    gp_input_kind() == INPUT_MENU) {
		int vertical = (int)SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN) -
		               (int)SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP);
		if (axis == SDL_CONTROLLER_AXIS_LEFTY) {
			if (vertical || SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT) ||
			    SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT))
				return vertical * 32767;
			return SDL_GameControllerGetAxis(pad, axis);
		}
		if (vertical)
			return 0;
		int horizontal = (int)SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) -
		                 (int)SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
		if (horizontal)
			return horizontal * 32767;
		return SDL_GameControllerGetAxis(pad, axis);
	}
	Sint16 value = SDL_GameControllerGetAxis(pad, axis);

	if ((uint8_t)(axis - SDL_CONTROLLER_AXIS_TRIGGERLEFT) < 2 && sdl_menu_triggers()) {
		int left = (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT);
		int shoulder = left ? SDL_CONTROLLER_BUTTON_LEFTSHOULDER : SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
		if (SDL_GameControllerGetButton(pad, shoulder)) {
			if (trigger_log_count++ < 20)
				log_printf("[input] %s pressed: %s trigger for the game", left ? "L" : "R", left ? "left" : "right");
			value = 0x7fff;
		}
	}
	return value;
}

const so_override_t sdl_overrides[] = {
#include "tables/sdl.inc"
};
const int sdl_override_count = sizeof(sdl_overrides) / sizeof(sdl_overrides[0]);
