#ifndef JE_LANG_H
#define JE_LANG_H

#define LANG_AUTO (-1)          /* follow the system language */

/* Aspyr's ASL_Language values, as getCurrentLanguage returns them. */
enum {
	ASL_ENGLISH = 0,
	ASL_CHINESE_SIMPLIFIED = 1,
	ASL_CHINESE_TRADITIONAL = 2,
	ASL_CZECH = 3,
	ASL_FRENCH = 4,
	ASL_GERMAN = 5,
	ASL_HUNGARIAN = 6,
	ASL_ITALIAN = 7,
	ASL_JAPANESE = 8,
	ASL_KOREAN = 9,
	ASL_POLISH = 10,
	ASL_PORTUGUESE = 11,
	ASL_PORTUGUESE_BR = 12,
	ASL_RUSSIAN = 13,
	ASL_SPANISH = 14,
	ASL_UNDEFINED = 15,
};

int lang_parse(const char *text);   /* LANG_AUTO, ASL_*, or -2 */
void lang_init(void);
int lang_current(void);

#endif
