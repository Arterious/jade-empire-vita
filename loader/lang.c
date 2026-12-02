/* The game's language: Language= in settings.ini, or the Vita's system language. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <psp2/system_param.h>

#include "lang.h"
#include "log.h"
#include "plat.h"
#include "usercfg.h"

static int lang_value = ASL_ENGLISH;

static const struct {
	const char *name;
	const char *code;
	int asl;
} lang_names[] = {
	{ "English", "en", ASL_ENGLISH },
	{ "French", "fr", ASL_FRENCH },
	{ "German", "de", ASL_GERMAN },
	{ "Spanish", "es", ASL_SPANISH },
	{ "Italian", "it", ASL_ITALIAN },
	{ "Polish", "pl", ASL_POLISH },
	{ "Russian", "ru", ASL_RUSSIAN },
	{ "Czech", "cs", ASL_CZECH },
	{ "Hungarian", "hu", ASL_HUNGARIAN },
	{ "Chinese", "zh", ASL_CHINESE_SIMPLIFIED },
};
#define LANG_NAMES (sizeof(lang_names) / sizeof(lang_names[0]))

/* The game's own folder codes. */
static const struct {
	const char *code;
	int asl;
} lang_folders[] = {
	{ "eng", ASL_ENGLISH }, { "fre", ASL_FRENCH }, { "deu", ASL_GERMAN }, { "ger", ASL_GERMAN },
	{ "spa", ASL_SPANISH }, { "ita", ASL_ITALIAN }, { "pol", ASL_POLISH }, { "rus", ASL_RUSSIAN },
	{ "cze", ASL_CZECH }, { "hun", ASL_HUNGARIAN }, { "chi", ASL_CHINESE_SIMPLIFIED },
};

static const char *lang_name(int asl) {
	if (asl == ASL_CHINESE_TRADITIONAL)
		return "Chinese";
	for (unsigned i = 0; i < LANG_NAMES; i++)
		if (lang_names[i].asl == asl)
			return lang_names[i].name;
	return "?";
}

int lang_parse(const char *text) {
	if (!text || !*text)
		return -2;
	if (!strcasecmp(text, "Auto") || !strcasecmp(text, "System"))
		return LANG_AUTO;
	for (unsigned i = 0; i < LANG_NAMES; i++)
		if (!strcasecmp(text, lang_names[i].name) || !strcasecmp(text, lang_names[i].code))
			return lang_names[i].asl;
	for (unsigned i = 0; i < sizeof(lang_folders) / sizeof(lang_folders[0]); i++)
		if (!strcasecmp(text, lang_folders[i].code))
			return lang_folders[i].asl;
	char *end;
	long n = strtol(text, &end, 10);
	if (end != text && *end == '\0' && n >= LANG_AUTO && n < ASL_UNDEFINED)
		return (int)n;
	return -2;
}

/* The Vita has no Czech or Hungarian, so those are only set in settings.ini. */
static int lang_from_system(int sys) {
	switch (sys) {
	case SCE_SYSTEM_PARAM_LANG_FRENCH:     return ASL_FRENCH;
	case SCE_SYSTEM_PARAM_LANG_SPANISH:    return ASL_SPANISH;
	case SCE_SYSTEM_PARAM_LANG_GERMAN:     return ASL_GERMAN;
	case SCE_SYSTEM_PARAM_LANG_ITALIAN:    return ASL_ITALIAN;
	case SCE_SYSTEM_PARAM_LANG_RUSSIAN:    return ASL_RUSSIAN;
	case SCE_SYSTEM_PARAM_LANG_CHINESE_T:  return ASL_CHINESE_TRADITIONAL;
	case SCE_SYSTEM_PARAM_LANG_CHINESE_S:  return ASL_CHINESE_SIMPLIFIED;
	case SCE_SYSTEM_PARAM_LANG_POLISH:     return ASL_POLISH;
	default:                               return ASL_ENGLISH;
	}
}

static const int menu_langs[] = {
	ASL_ENGLISH, ASL_FRENCH, ASL_GERMAN, ASL_SPANISH, ASL_ITALIAN,
	ASL_POLISH, ASL_RUSSIAN, ASL_CZECH, ASL_HUNGARIAN, ASL_CHINESE_SIMPLIFIED,
};
#define MENU_LANGS ((int)(sizeof(menu_langs) / sizeof(menu_langs[0])))

/* ASCII only: the debug font has no accents. */
static const char *menu_label(int asl) {
	switch (asl) {
	case ASL_ENGLISH:   return "English";
	case ASL_FRENCH:    return "French (Francais)";
	case ASL_GERMAN:    return "German (Deutsch)";
	case ASL_SPANISH:   return "Spanish (Espanol)";
	case ASL_ITALIAN:   return "Italian (Italiano)";
	case ASL_POLISH:    return "Polish (Polski)";
	case ASL_RUSSIAN:   return "Russian (Russkiy)";
	case ASL_CZECH:     return "Czech (Cestina)";
	case ASL_HUNGARIAN: return "Hungarian (Magyar)";
	default:            return "Chinese (Zhongwen)";
	}
}

static int lang_pick(int setting, int system_asl) {
	char auto_label[0x40];
	snprintf(auto_label, sizeof(auto_label), "Automatic (Vita language: %s)", lang_name(system_asl));
	const char *items[1 + MENU_LANGS];
	items[0] = auto_label;
	int selected = 0;
	for (int i = 0; i < MENU_LANGS; i++) {
		items[1 + i] = menu_label(menu_langs[i]);
		if (setting == menu_langs[i] ||
		    (setting == ASL_CHINESE_TRADITIONAL && menu_langs[i] == ASL_CHINESE_SIMPLIFIED))
			selected = 1 + i;
	}
	log_printf("[lang] language menu");
	int choice = screen_menu("Game language", items, 1 + MENU_LANGS, selected);
	if (choice < 0 || choice == selected) {
		log_printf("[lang] language menu: kept the current setting");
		return setting;
	}
	int chosen = choice == 0 ? LANG_AUTO : menu_langs[choice - 1];
	const char *text = chosen == LANG_AUTO ? "Auto" : lang_name(chosen);
	if (cfg_set_vita("Language", text, chosen) != 0)
		log_printf("[lang] Language=%s could not be saved, used for this session only", text);
	return chosen;
}

void lang_init(void) {
	int sys = plat_system_language();
	int system_asl = sys < 0 ? ASL_ENGLISH : lang_from_system(sys);
	int setting = cfg_get_int("Language", LANG_AUTO);
	if (setting != LANG_AUTO && (setting < 0 || setting >= ASL_UNDEFINED)) {
		log_printf("[lang] Language=%d is not a language, using Auto", setting);
		setting = LANG_AUTO;
	}
	if (plat_select_done())
		setting = lang_pick(setting, system_asl);

	if (setting == LANG_AUTO) {
		lang_value = system_asl;
		log_printf("[lang] Language=Auto: system language %d, game language %s (%d)",
		           sys, lang_name(lang_value), lang_value);
	} else {
		lang_value = setting;
		log_printf("[lang] Language=%s (%d)", lang_name(lang_value), lang_value);
	}
}

int lang_current(void) {
	return lang_value;
}
