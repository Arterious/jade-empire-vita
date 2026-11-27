#ifndef JE_INPUT_H
#define JE_INPUT_H

#include "so_util.h"

enum {
	INPUT_NONE = 0,         /* nothing read yet */
	INPUT_COMBAT = 1,       /* CXbInput::GetCombatInput */
	INPUT_MENU = 2,         /* CXbInput::GetGUIInput: menus and the in-game menu */
	INPUT_MINIGAME = 3,     /* CXbInput::GetMinigameInput: the dragonfly minigame */
	INPUT_FIELD = 4,        /* CXbInput::GetPCInput: walking around */
	INPUT_PLACEABLE = 5,    /* CXbInput::GetPlaceableInput */
	INPUT_MOVIE = 6,        /* CXbInput::GetMovieInput */
	INPUT_COUNT = 7
};

/* Hooks the six CXbInput functions of libJadeEmpireCore.so (called by
 * gamepatch_install, which keeps the order of the [patch] lines). */
void input_install(so_module_t *core);
/* Once per presented frame: logs the first one. */
void input_first_frame(void);

#endif
