#ifndef JE_SNDCACHE_H
#define JE_SNDCACHE_H

#include "so_util.h"

/* Sound effects decoded once and played as PCM (sndcache.c, SoundCache). */

/* Wraps the Miles file callbacks the game sets (AIL_set_file_callbacks). */
void sndcache_install(so_module_t *core);

int sndcache_stream_name(const char *filename, char *out, int size);
/* What became of a stream opened under the PCM name: 1 played, 0 refused. */
void sndcache_opened(int played_pcm);
/* " | sound effects: ..." for the [speed] line; 0 when off. */
uint32_t sndcache_trim_pressure(void);
int sndcache_report(char *out, int size);

#endif
