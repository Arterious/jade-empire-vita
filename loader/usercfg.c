#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "config.h"
#include "lang.h"
#include "log.h"
#include "plat.h"
#include "replace.h"
#include "usercfg.h"

#define CFG_MAX_ENTRIES 96
#define CFG_NAME_LEN 0x20

static int cfg_store(const char *buf, uint32_t size) {
	const char *stage = CFG_PATH ".je-new";
	if (plat_write_file(stage, buf, size) < 0)
		return -1;
	uint32_t read_size = 0;
	void *copy = plat_read_file(stage, &read_size);
	int valid = copy && read_size == size && memcmp(copy, buf, size) == 0;
	free(copy);
	if (!valid || je_replace_file(stage, CFG_PATH) < 0)
		return -1;
	return 0;
}

/* The file written when none exists. */
static const char cfg_default_text[] =
	"[Render]\n"
	"BloomLighting=0\n"
	"\n"
	"[Vita]\n"
	"Language=Auto\n"
	"MenuTriggers=1\n"
	"Resolution=960\n"
	"VSync=1\n"
	"FramePacing=1\n"
	"DirectCalls=0\n"
	"HeapCache=1\n"
	"D3DThread=1\n"
	"ConstantCache=1\n"
	"GrassDistance=14\n"
	"GrassWind=7\n"
	"GrassWindEvery=3\n"
	"Particles=35\n"
	"DialogReplyHeight=28\n"
	"LODDistance=45\n"
	"MapFogEvery=10\n"
	"VertexCopyRange=1\n"
	"VertexCache=0\n"
	"RoomCache=1\n"
	"SoundCache=1\n"
	"SoundCacheSecondUse=0\n"
	"SavePreviewDelayMs=150\n"
	"SoundCacheMB=16\n"
	"GuiEvery=1\n"
	"AreaLoadSleeps=0\n"
	"InflateAhead=1\n"
	"SaveCompression=1\n"
	"ShaderWarmup=1\n"
	"VertexBuffersOnGPU=1\n"
	"VertexBuffersOnGPUMB=24\n"
	"GLThread=1\n"
	"GLThreadAnswers=1\n"
	"ListenerThread=1\n"
	"SoundHelper=1\n"
	"PinThreads=1\n"
	"CompressedTextures=1\n"
	"CompactConstants=1\n"
	"ProfileMinutes=0\n"
	"Defaults=49\n";
/* The [Vita] options, with the text appended to an existing file that does
 * not mention them yet. */
static const struct {
	const char *key;
	const char *text;
} cfg_vita_options[] = {
	{ "Language",
	  "Language=Auto\n" },
	{ "Resolution",
	  "Resolution=960\n" },
	{ "VSync",
	  "VSync=1\n" },
	{ "ConstantCache",
	  "ConstantCache=1\n" },
	{ "ProfileMinutes",
	  "ProfileMinutes=0\n" },
	{ "GrassDistance",
	  "GrassDistance=14\n" },
	{ "ListenerThread",
	  "ListenerThread=1\n" },
	{ "SoundHelper",
	  "SoundHelper=1\n" },
	{ "PinThreads",
	  "PinThreads=1\n" },
	{ "CompressedTextures",
	  "CompressedTextures=1\n" },
	{ "CompactConstants",
	  "CompactConstants=1\n" },
	{ "GrassWind",
	  "GrassWind=7\n" },
	{ "GrassWindEvery",
	  "GrassWindEvery=3\n" },
	{ "Particles",
	  "Particles=35\n" },
	{ "DialogReplyHeight",
	  "DialogReplyHeight=28\n" },
	{ "LODDistance",
	  "LODDistance=45\n" },
	{ "MapFogEvery",
	  "MapFogEvery=10\n" },
	{ "VertexCopyRange",
	  "VertexCopyRange=1\n" },
	{ "VertexCache",
	  "VertexCache=0\n" },
	{ "RoomCache",
	  "RoomCache=1\n" },
	{ "SoundCache",
	  "SoundCache=1\n" },
	{ "SoundCacheSecondUse", "SoundCacheSecondUse=0\n" },
	{ "SavePreviewDelayMs", "SavePreviewDelayMs=150\n" },
	{ "SoundCacheMB",
	  "SoundCacheMB=16\n" },
	{ "GuiEvery",
	  "GuiEvery=1\n" },
	{ "AreaLoadSleeps",
	  "AreaLoadSleeps=0\n" },
	{ "InflateAhead",
	  "InflateAhead=1\n" },
	{ "SaveCompression",
	  "SaveCompression=1\n" },
	{ "ShaderWarmup",
	  "ShaderWarmup=1\n" },
	{ "VertexBuffersOnGPU",
	  "VertexBuffersOnGPU=1\n" },
	{ "VertexBuffersOnGPUMB",
	  "VertexBuffersOnGPUMB=24\n" },
	{ "GLThread",
	  "GLThread=1\n" },
	{ "GLThreadAnswers",
	  "GLThreadAnswers=1\n" },
	{ "FramePacing",
	  "FramePacing=1\n" },
	{ "DirectCalls",
	  "DirectCalls=0\n" },
	{ "HeapCache",
	  "HeapCache=1\n" },
	{ "D3DThread",
	  "D3DThread=1\n" },
	{ "Defaults",
	  "Defaults=49\n" },
};
#define CFG_NUM_VITA_OPTIONS (sizeof(cfg_vita_options) / sizeof(cfg_vita_options[0]))

typedef struct {
	char section[CFG_NAME_LEN];
	char key[CFG_NAME_LEN];
	int value;
} cfg_entry_t;

static int cfg_count;
static cfg_entry_t cfg_entries[CFG_MAX_ENTRIES];

int g_screen_w = 960;
int g_screen_h = 544;

/* Skips leading white space and cuts trailing white space off, in place. */
static char *cfg_trim(char *s) {
	while (*s && isspace((unsigned char)*s))
		s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

static int cfg_find(const char *section, const char *key) {
	for (int i = 0; i < cfg_count; i++)
		if (!strcasecmp(cfg_entries[i].section, section) && !strcasecmp(cfg_entries[i].key, key))
			return i;
	return -1;
}

/* Parses the text in place (it is cut into lines). */
static void cfg_parse(char *text) {
	char section[CFG_NAME_LEN];
	int line_no = 0;

	memset(section, 0, sizeof(section));
	while (text) {
		char *line = text;
		char *nl = strchr(line, '\n');
		if (nl) {
			text = nl + 1;
			*nl = '\0';
		} else {
			text = NULL;
		}
		line_no++;

		line = cfg_trim(line);
		if (*line == '#' || *line == ';' || *line == '\0')
			continue;

		if (*line == '[') {
			char *close = strchr(line, ']');
			if (close)
				*close = '\0';
			snprintf(section, sizeof(section), "%s", cfg_trim(line + 1));
			continue;
		}

		char *eq = strchr(line, '=');
		if (!eq || section[0] == '\0') {
			log_printf("[cfg] settings.ini line %d ignored: %s", line_no, line);
			continue;
		}
		*eq = '\0';
		char *key = cfg_trim(line);
		char *val = cfg_trim(eq + 1);
		char *end;
		long number = strtol(val, &end, 10);
		/* Language= also takes a name or code */
		if (!strcasecmp(section, "Vita") && !strcasecmp(key, "Language") && (end == val || *end != '\0')) {
			int lang = lang_parse(val);
			if (lang < LANG_AUTO) {
				log_printf("[cfg] settings.ini line %d: Language \"%s\" not known, using Auto", line_no, val);
				lang = LANG_AUTO;
			}
			number = lang;
			end = val + 1;
		}
		if (end == val || *key == '\0') {
			log_printf("[cfg] settings.ini line %d ignored: \"%s\" is not a whole number", line_no, val);
			continue;
		}

		int idx = cfg_find(section, key);
		if (idx < 0) {
			if (cfg_count == CFG_MAX_ENTRIES) {
				log_printf("[cfg] settings.ini line %d ignored: more than %d settings", line_no, CFG_MAX_ENTRIES);
				continue;
			}
			idx = cfg_count++;
		}
		snprintf(cfg_entries[idx].section, CFG_NAME_LEN, "%s", section);
		snprintf(cfg_entries[idx].key, CFG_NAME_LEN, "%s", key);
		cfg_entries[idx].value = number;
	}
}

/* Which defaults the file was written with: the Defaults= line, 0 before
 * there was one (loader 0.1.24). CFG_DEFAULTS matches the Defaults= text. */
#define CFG_DEFAULTS 49

static const struct {
	int since;
	const char *key;
	int old_value;
	int new_value;
} cfg_migrations[] = {
	{ 24, "GrassDistance", 20, 16 },
	{ 24, "GrassWindEvery", 2, 3 },
	{ 26, "GrassDistance", 16, 14 },
	{ 26, "Particles", 50, 35 },
	{ 26, "LODDistance", 60, 45 },
	{ 26, "MapFogEvery", 6, 10 },
	{ 29, "DialogReplyHeight", 56, 28 },
	{ 29, "GuiEvery", 2, 1 },
	{ 32, "VertexCache", 1, 0 },
	{ 32, "SoundCacheMB", 24, 40 },
	{ 34, "InflateAhead", 2, 1 },
	{ 40, "SoundCacheMB", 40, 16 },
	{ 49, "DirectCalls", 1, 0 },
};

/* Replaces the line "\nkey=old" (followed by the end of the line) with
 * "\nkey=new" in *text, which may grow. 1 when replaced. */
static int cfg_replace_line(char **text, uint32_t *size, const char *key, int old_value, int new_value) {
	char old_line[0x40], new_line[0x40];
	int old_len = snprintf(old_line, sizeof(old_line), "\n%s=%d", key, old_value);
	int new_len = snprintf(new_line, sizeof(new_line), "\n%s=%d", key, new_value);
	for (char *pos = strstr(*text, old_line); pos; pos = strstr(pos + 1, old_line)) {
		char after = pos[old_len];
		if (after != '\n' && after != '\r' && after != ' ' && after != '\t' && after != '\0')
			continue;
		uint32_t at = (uint32_t)(pos - *text);
		uint32_t new_size = *size - old_len + new_len;
		char *out = malloc(new_size + 1);
		if (!out)
			return 0;
		memcpy(out, *text, at);
		memcpy(out + at, new_line, new_len);
		memcpy(out + at + new_len, *text + at + old_len, *size - at - old_len);
		out[new_size] = '\0';
		free(*text);
		*text = out;
		*size = new_size;
		return 1;
	}
	return 0;
}

static void cfg_migrate(int file_defaults) {
	uint32_t size = 0;
	char *file = plat_read_file(CFG_PATH, &size);
	if (!file)
		return;
	char *text = malloc(size + 1);
	if (!text) {
		free(file);
		return;
	}
	memcpy(text, file, size);
	text[size] = '\0';
	free(file);
	int changed = 0;
	for (unsigned i = 0; i < sizeof(cfg_migrations) / sizeof(cfg_migrations[0]); i++) {
		if (cfg_migrations[i].since <= file_defaults)
			continue;
		int idx = cfg_find("Vita", cfg_migrations[i].key);
		if (idx < 0 || cfg_entries[idx].value != cfg_migrations[i].old_value)
			continue;
		if (!cfg_replace_line(&text, &size, cfg_migrations[i].key, cfg_migrations[i].old_value,
		                      cfg_migrations[i].new_value))
			continue;
		cfg_entries[idx].value = cfg_migrations[i].new_value;
		changed = 1;
		log_printf("[cfg] settings.ini: %s %d -> %d (the new default)", cfg_migrations[i].key,
		           cfg_migrations[i].old_value, cfg_migrations[i].new_value);
	}
	/* The file now has this loader's defaults. Without a Defaults= line the
	 * new options below add one. */
	int idx = cfg_find("Vita", "Defaults");
	if (idx >= 0 && cfg_replace_line(&text, &size, "Defaults", file_defaults, CFG_DEFAULTS)) {
		cfg_entries[idx].value = CFG_DEFAULTS;
		changed = 1;
	}
	if (changed && cfg_store(text, size) != 0)
		log_printf("[cfg] settings.ini could not be updated");
	free(text);
}

/* Writes key=text to [Vita] in settings.ini. */
int cfg_set_vita(const char *key, const char *text, int value) {
	uint32_t size = 0;
	char *file = plat_read_file(CFG_PATH, &size);
	if (!file) {
		file = strdup("");
		size = 0;
		if (!file)
			return -1;
	}
	char line_text[0x60];
	int line_len = snprintf(line_text, sizeof(line_text), "%s=%s", key, text);
	size_t key_len = strlen(key);

	int in_vita = 0;
	uint32_t at = 0, start = 0, end = 0;
	int found = 0;
	while (at < size) {
		uint32_t line_end = at;
		while (line_end < size && file[line_end] != '\n' && file[line_end] != '\r')
			line_end++;
		uint32_t p = at;
		while (p < line_end && (file[p] == ' ' || file[p] == '\t'))
			p++;
		if (p < line_end && file[p] == '[') {
			in_vita = line_end - p >= 6 && !strncasecmp(file + p, "[Vita]", 6);
		} else if (in_vita && line_end - p > key_len && !strncasecmp(file + p, key, key_len)) {
			uint32_t q = p + key_len;
			while (q < line_end && (file[q] == ' ' || file[q] == '\t'))
				q++;
			if (q < line_end && file[q] == '=') {
				start = p;
				end = line_end;
				found = 1;
				break;
			}
		}
		at = line_end;
		while (at < size && (file[at] == '\n' || file[at] == '\r'))
			at++;
	}

	char *out;
	uint32_t out_size;
	if (found) {
		out_size = size - (end - start) + line_len;
		out = malloc(out_size + 1);
		if (out) {
			memcpy(out, file, start);
			memcpy(out + start, line_text, line_len);
			memcpy(out + start + line_len, file + end, size - end);
		}
	} else {
		const char *head = size && file[size - 1] != '\n' ? "\n\n[Vita]\n" : "\n[Vita]\n";
		size_t head_len = strlen(head);
		out_size = size + head_len + line_len + 1;
		out = malloc(out_size + 1);
		if (out) {
			memcpy(out, file, size);
			memcpy(out + size, head, head_len);
			memcpy(out + size + head_len, line_text, line_len);
			out[out_size - 1] = '\n';
		}
	}
	free(file);
	if (!out)
		return -1;
	int err = cfg_store(out, out_size);
	free(out);
	if (err != 0) {
		log_printf("[cfg] settings.ini could not be updated with %s", line_text);
		return -1;
	}

	int idx = cfg_find("Vita", key);
	if (idx < 0 && cfg_count < CFG_MAX_ENTRIES) {
		idx = cfg_count++;
		snprintf(cfg_entries[idx].section, CFG_NAME_LEN, "%s", "Vita");
		snprintf(cfg_entries[idx].key, CFG_NAME_LEN, "%s", key);
	}
	if (idx >= 0)
		cfg_entries[idx].value = value;
	log_printf("[cfg] settings.ini: %s", line_text);
	return 0;
}

int cfg_get_int(const char *key, int def) {
	if (key) {
		int idx = cfg_find("Vita", key);
		if (idx >= 0)
			return cfg_entries[idx].value;
	}
	return def;
}

static size_t cfg_strip_comments(char *text) {
	char *out = text;
	for (char *line = text; *line;) {
		char *end = strchr(line, '\n');
		size_t length = end ? (size_t)(end - line + 1) : strlen(line);
		char *first = line;
		while (*first == ' ' || *first == '\t') first++;
		if (*first != ';' && *first != '#') {
			char *mark = strpbrk(first, ";#\n");
			if (mark && (*mark == ';' || *mark == '#') && memchr(first, '=', mark - first)) {
				char *cut = mark;
				while (cut > first && (cut[-1] == ' ' || cut[-1] == '\t')) cut--;
				size_t keep = (size_t)(cut - line);
				memmove(out, line, keep);
				out += keep;
				if (end && end > mark && end[-1] == '\r') *out++ = '\r';
				if (end) *out++ = '\n';
			} else {
				memmove(out, line, length);
				out += length;
			}
		}
		line += length;
	}
	*out = 0;
	return (size_t)(out - text);
}

void cfg_load(void) {
	if (je_recover_file(CFG_PATH) < 0) {
		log_printf("[cfg] settings recovery failed; using built-in defaults");
		return;
	}
	if (!plat_exists(CFG_PATH)) {
		int err = cfg_store(cfg_default_text, sizeof(cfg_default_text) - 1);
		log_printf("[cfg] %s did not exist: %s", CFG_PATH, err ? "could not write it" : "written with the defaults");
	}

	uint32_t size = 0;
	char *file = plat_read_file(CFG_PATH, &size);
	if (!file) {
		log_printf("[cfg] %s could not be read: using the defaults", CFG_PATH);
		char *copy = strdup(cfg_default_text);
		if (copy)
			cfg_parse(copy);
		free(copy);
	} else {
		char *text = realloc(file, size + 1);
		if (!text) {
			free(file);
		} else {
			text[size] = '\0';
			size_t clean_size = cfg_strip_comments(text);
			if (clean_size < size && cfg_store(text, clean_size) != 0)
				log_printf("[cfg] could not save cleaned settings");
			cfg_parse(text);
			free(text);
		}
	}

	/* Defaults that changed: a file written by an older loader that still
	 * holds an old default gets the new one, so the user's own choices stay. */
	int file_defaults = cfg_get_int("Defaults", 0);
	if (file_defaults < CFG_DEFAULTS)
		cfg_migrate(file_defaults);

	/* Options added by later versions are appended under a [Vita] header,
	 * with their explanation, so an old file gains them. */
	char added[0x1000];
	unsigned added_len = 0;
	for (unsigned i = 0; i < CFG_NUM_VITA_OPTIONS; i++) {
		const char *key = cfg_vita_options[i].key;
		if (cfg_find("Vita", key) >= 0)
			continue;
		if (added_len == 0) {
			memcpy(added, "\n[Vita]\n", 9);
			added_len = 8;
		}
		if (added_len < sizeof(added))
			added_len += snprintf(added + added_len, sizeof(added) - added_len, "%s", cfg_vita_options[i].text);
		log_printf("[cfg] settings.ini: adding the %s option", key);
	}
	if (added_len - 1 < 0xfff) {
		uint32_t old_size = 0;
		void *old = plat_read_file(CFG_PATH, &old_size);
		if (old) {
			size_t total = old_size + added_len;
			char *merged = malloc(total);
			if (merged) {
				memcpy(merged, old, old_size);
				memcpy(merged + old_size, added, added_len);
				if (cfg_store(merged, total) != 0)
					log_printf("[cfg] settings.ini could not be updated");
				free(merged);
			}
			free(old);
		}
	}

	for (int i = 0; i < cfg_count; i++)
		log_printf("[cfg] %s/%s = %d", cfg_entries[i].section, cfg_entries[i].key, cfg_entries[i].value);
	if (cfg_find("Vita", "Profiler") >= 0)
		log_printf("[cfg] Profiler is no longer used (ProfileMinutes replaced it)");
	log_printf("[cfg] %d settings from %s", cfg_count, CFG_PATH);

	/* Heights keep the 960 x 544 proportions (rounded to whole tiles). */
	int res = cfg_get_int("Resolution", 960);
	switch (res) {
	case 720: g_screen_w = res; g_screen_h = 408; break;
	case 640: g_screen_w = res; g_screen_h = 368; break;
	case 480: g_screen_w = res; g_screen_h = 272; break;
	case 960: break;
	default:
		log_printf("[cfg] Resolution %d is not one of 960, 720, 640, 480: using 960", res);
		break;
	}
	log_printf("[cfg] render resolution %d x %d%s", g_screen_w, g_screen_h,
	           g_screen_w < 960 ? ", scaled up by the display" : "");
}

int cfg_lookup(const char *section, const char *key, int *value) {
	if (!section || !key)
		return 0;
	if (!strcasecmp(section, "Vita"))   /* the loader's own section is not the game's to read */
		return 0;
	int idx = cfg_find(section, key);
	if (idx < 0)
		return 0;
	*value = cfg_entries[idx].value;
	return 1;
}
