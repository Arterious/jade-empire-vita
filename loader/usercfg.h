#ifndef JE_USERCFG_H
#define JE_USERCFG_H

/* settings.ini: the game's own sections ([Render] and so on, which the
 * game reads through gamepatch) and the loader's [Vita] section. */
void cfg_load(void);
int cfg_get_int(const char *key, int def);     /* [Vita] key */
int cfg_set_vita(const char *key, const char *text, int value);   /* writes key=text to settings.ini */
int cfg_lookup(const char *section, const char *key, int *value);

extern int g_screen_w, g_screen_h;              /* render resolution (Resolution) */

#endif
