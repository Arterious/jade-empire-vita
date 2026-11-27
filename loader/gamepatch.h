#ifndef JE_GAMEPATCH_H
#define JE_GAMEPATCH_H

#include <stdint.h>

#include "so_util.h"

/* Patches to the game's libraries: see gamepatch.c (and input.c). */

/* libJadeEmpireCore.so: every patch and hook; logs one "[patch]" line each. */
void gamepatch_install(so_module_t *core);
/* "[speed]" line: what the speed options did in the last 10 seconds; the
 * watchdog calls it once a second. */
void gp_speed_report(void);

/* libObbVfs.so: called before gamepatch_install. */
void gamepatch_obbvfs(so_module_t *obbvfs);

/* What the game reads input for (INPUT_* in input.h; defined in input.c). */
int gp_input_kind(void);

/* The je_sound helper's counters, totals since the start, in the order of
 * the "[prof] sound helper" line. */
enum {
	GP_LISTENER_VALUES = 0,  /* listener values the game handed to the helper */
	GP_LISTENER_PASSES,      /* helper passes that set them */
	GP_VOLUMES_QUEUED,       /* volume changes queued for the helper */
	GP_VOLUMES_REPLACED,     /* ... that replaced one still queued */
	GP_VOLUMES_AT_START,     /* set at once because their sound started this frame */
	GP_VOLUMES_EARLY,        /* queued ones set before a call on the same sample */
	GP_VOLUMES_DROPPED,      /* queued ones dropped: sample released or stream closed */
	GP_STREAMS_CLOSED,       /* finished streams closed by the helper */
	GP_GAME_WAITS,           /* times the game thread waited for the helper */
	GP_GAME_WAIT_US,         /* ... in microseconds */
	GP_OPEN_RETRIES,         /* stream opens and sample allocations tried again */
	GP_STOPS_CLOSED,         /* of GP_STREAMS_CLOSED: stopped ones (SOUNDAPI_Stop and the like) */
	GP_REVERBS_QUEUED,       /* master reverb settings made by the helper */
	GP_RETRY_SUCCESS,
	GP_CLOSE_PEAK,
	GP_NUM_COUNTERS
};
void gp_counters(uint32_t out[GP_NUM_COUNTERS]);

void gp_sound_counters(uint32_t *levels_sent, uint32_t *kb_sent, uint32_t *reserved,
                       uint32_t *levels_left, uint32_t *surfaces_left);
/* Despite the name: how many RenderSystem::Log lines the game wrote. */
uint32_t gp_skin_calls(void);

#endif
