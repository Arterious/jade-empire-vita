#include <stdint.h>

#include "gamepatch.h"
#include "input.h"
#include "log.h"
#include "so_util.h"

/* ---- the first frame ---- */

static unsigned frames_presented;

/* Called after every buffer swap: only the first one is logged. */
void input_first_frame(void) {
	if (frames_presented++ == 0)
		log_printf("[input] first frame presented");
}

/* ---- the input kind ---- */

static const char *const input_names[INPUT_COUNT] = {
	[INPUT_NONE] = "none",
	[INPUT_COMBAT] = "combat",
	[INPUT_MENU] = "menu",
	[INPUT_MINIGAME] = "minigame",
	[INPUT_FIELD] = "field",
	[INPUT_PLACEABLE] = "placeable",
	[INPUT_MOVIE] = "movie",
};

#define INPUT_MAX_LINES 60    /* "[input] the game reads ..." lines in one run */

static int input_kind = INPUT_NONE;
static int input_lines;

/* The game's functions: their results go back to the game as they are. */
static uint32_t (*real_get_movie_input)(void *input);
static uint32_t (*real_get_placeable_input)(void *input);
static uint32_t (*real_get_pc_input)(void *input);
static uint32_t (*real_get_minigame_input)(void *input);
static uint32_t (*real_get_gui_input)(void *input, int which);
static uint32_t (*real_get_combat_input)(void *input);

static void input_seen(int kind) {
	if (kind == input_kind)
		return;
	if (input_lines++ < INPUT_MAX_LINES)
		log_printf("[input] the game reads %s input (was %s)", input_names[kind], input_names[input_kind]);
	input_kind = kind;
}

int gp_input_kind(void) {
	return input_kind;
}

static uint32_t hook_get_movie_input(void *input) {
	input_seen(INPUT_MOVIE);
	return real_get_movie_input(input);
}

static uint32_t hook_get_placeable_input(void *input) {
	input_seen(INPUT_PLACEABLE);
	return real_get_placeable_input(input);
}

static uint32_t hook_get_pc_input(void *input) {
	input_seen(INPUT_FIELD);
	return real_get_pc_input(input);
}

static uint32_t hook_get_minigame_input(void *input) {
	input_seen(INPUT_MINIGAME);
	return real_get_minigame_input(input);
}

static uint32_t hook_get_gui_input(void *input, int which) {
	input_seen(INPUT_MENU);
	return real_get_gui_input(input, which);
}

static uint32_t hook_get_combat_input(void *input) {
	input_seen(INPUT_COMBAT);
	return real_get_combat_input(input);
}

/* {symbol, where its address goes, our hook}, in the binary's order. */
static const struct {
	const char *name;
	void **real;
	void *hook;
} input_hooks[] = {
	{ "_ZN8CXbInput14GetCombatInputEv", (void **)&real_get_combat_input, (void *)hook_get_combat_input },
	{ "_ZN8CXbInput11GetGUIInputEi", (void **)&real_get_gui_input, (void *)hook_get_gui_input },
	{ "_ZN8CXbInput16GetMinigameInputEv", (void **)&real_get_minigame_input, (void *)hook_get_minigame_input },
	{ "_ZN8CXbInput10GetPCInputEv", (void **)&real_get_pc_input, (void *)hook_get_pc_input },
	{ "_ZN8CXbInput17GetPlaceableInputEv", (void **)&real_get_placeable_input, (void *)hook_get_placeable_input },
	{ "_ZN8CXbInput13GetMovieInputEv", (void **)&real_get_movie_input, (void *)hook_get_movie_input },
};

/* The game calls these through its PLT (CXbInput is called from other
 * classes), so redirecting the GOT slots catches every call. */
void input_install(so_module_t *core) {
	int slots = 0, missing = 0;

	for (unsigned i = 0; i < sizeof(input_hooks) / sizeof(input_hooks[0]); i++) {
		void *real = so_symbol(core, input_hooks[i].name);
		*input_hooks[i].real = real;
		if (real == NULL) {
			missing++;
			continue;
		}
		slots += so_patch_import(core, input_hooks[i].name, input_hooks[i].hook);
	}
	log_printf("[patch] input kind watch: %d call slots hooked, %d functions missing", slots, missing);
}
