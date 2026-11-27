#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zlib.h>

#include <psp2/io/fcntl.h>
#include "config.h"
#include "apk.h"
#include "log.h"
#include "plat.h"

#define EOCD_SIGNATURE        0x06054b50
#define CENTRAL_SIGNATURE     0x02014b50
#define LOCAL_SIGNATURE       0x04034b50
#define EOCD_SIZE             0x16
#define EOCD_SEARCH_MAX       0x10015        /* end record plus a 64 KB comment */
#define CENTRAL_ENTRY_SIZE    0x2e
#define LOCAL_HEADER_SIZE     0x1e

typedef struct {
	const char *entry;                       /* name inside the APK */
	const char *dest;                        /* where it is written */
} apk_file_t;

/* The first four are the libraries the loader needs; the others come along. */
static const apk_file_t apk_files[] = {
	{ "lib/armeabi-v7a/libJadeEmpireCore.so", "ux0:data/jadeempire/libJadeEmpireCore.so" },
	{ "lib/armeabi-v7a/libc++_shared.so", "ux0:data/jadeempire/libc++_shared.so" },
	{ "lib/armeabi-v7a/libiconv.so", "ux0:data/jadeempire/libiconv.so" },
	{ "lib/armeabi-v7a/libObbVfs.so", "ux0:data/jadeempire/libObbVfs.so" },
	{ "assets/subtitles.otf", "ux0:data/jadeempire/assets/subtitles.otf" },
	{ "assets/api_key.txt", "ux0:data/jadeempire/assets/api_key.txt" },
};
#define APK_FILE_COUNT (sizeof(apk_files) / sizeof(apk_files[0]))
#define APK_LIB_COUNT 4

static uint16_t rd16(const uint8_t *p) {
	return p[0] | (p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

int apk_libs_present(void) {
	for (int i = 0; i < APK_LIB_COUNT; i++)
		if (!plat_exists(apk_files[i].dest))
			return 0;
	return 1;
}

int apk_find(char *out, int size) {
	DIR *dir = opendir("ux0:data/jadeempire");
	if (!dir)
		return 0;
	struct dirent *e;
	while ((e = readdir(dir)) != NULL) {
		size_t len = strlen(e->d_name);
		if (len >= 5 && strcasecmp(e->d_name + len - 4, ".apk") == 0) {
			snprintf(out, size, "ux0:data/jadeempire/%s", e->d_name);
			closedir(dir);
			return 1;
		}
	}
	closedir(dir);
	return 0;
}

/* Android APKs use a classic ZIP directory. Vita stdio offsets are signed
 * 32-bit, so access the archive through sceIoLseek even for small entries. */
static int read_bytes(int fd, void *buf, unsigned size) {
	unsigned done = 0;
	while (done < size) {
		int n = sceIoRead(fd, (char *)buf + done, size - done);
		if (n <= 0) return -1;
		done += n;
	}
	return 0;
}

static int copy_member(int fd, const uint8_t *entry, uint64_t limit, const char *dst) {
	uint8_t header[LOCAL_HEADER_SIZE];
	unsigned method = rd16(entry + 10), packed = rd32(entry + 20), size = rd32(entry + 24);
	uint64_t offset = rd32(entry + 42);
	if ((rd16(entry + 8) & 1) || (method != 0 && method != 8) ||
	    (method == 0 && packed != size) || offset + sizeof(header) > limit ||
	    sceIoLseek(fd, offset, SEEK_SET) < 0 || read_bytes(fd, header, sizeof(header)) ||
	    rd32(header) != LOCAL_SIGNATURE || rd16(header + 8) != method) return -1;
	offset += sizeof(header) + rd16(header + 26) + rd16(header + 28);
	if (offset + packed > limit || sceIoLseek(fd, offset, SEEK_SET) < 0) return -1;

	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.partial", dst);
	FILE *out = fopen(tmp, "wb");
	if (!out) return -1;
	enum { CHUNK = 65536 };
	uint8_t *buf = malloc(2 * CHUNK);
	z_stream z = {0};
	int inflated = method == 8 && inflateInit2(&z, -MAX_WBITS) == Z_OK;
	int ok = buf && (method == 0 || inflated);
	unsigned written = 0;
	uLong crc = crc32(0, NULL, 0);
	int ended = 0;
	while (ok && (packed || (inflated && !ended))) {
		if (z.avail_in == 0 && packed) {
			unsigned n = packed < CHUNK ? packed : CHUNK;
			if (read_bytes(fd, buf, n)) { ok = 0; break; }
			packed -= n;
			z.next_in = buf;
			z.avail_in = n;
		}
		unsigned n = z.avail_in;
		uint8_t *data = buf;
		if (inflated) {
			data = buf + CHUNK;
			z.next_out = data;
			z.avail_out = CHUNK;
			int status = inflate(&z, Z_NO_FLUSH);
			ended = status == Z_STREAM_END;
			if ((!ended && status != Z_OK) || (ended && (packed || z.avail_in))) { ok = 0; break; }
			n = CHUNK - z.avail_out;
		} else {
			z.avail_in = 0;
		}
		if (n > size - written || fwrite(data, 1, n, out) != n) { ok = 0; break; }
		crc = crc32(crc, data, n);
		written += n;
	}
	if (inflated) inflateEnd(&z);
	free(buf);
	if (fclose(out) != 0) ok = 0;
	if (ok && written == size && crc == rd32(entry + 16) && rename(tmp, dst) == 0) return 0;
	remove(tmp);
	return -1;
}

int apk_extract(const char *path, int need_main, int need_patch) {
	int fd = sceIoOpen(path, SCE_O_RDONLY, 0);
	if (fd < 0) return -1;
	int result = -1;
	int64_t size = sceIoLseek(fd, 0, SEEK_END);
	uint8_t *tail = NULL;
	if (size < EOCD_SIZE) goto done;
	unsigned len = size < EOCD_SEARCH_MAX ? (unsigned)size : EOCD_SEARCH_MAX;
	tail = malloc(len);
	if (!tail || sceIoLseek(fd, size - len, SEEK_SET) < 0 || read_bytes(fd, tail, len)) goto done;
	int i = (int)len - EOCD_SIZE;
	while (i >= 0 && (rd32(tail+i) != EOCD_SIGNATURE || i+EOCD_SIZE+rd16(tail+i+20) != len)) i--;
	if (i < 0) goto done;
	uint8_t *end = tail+i;
	unsigned count = rd16(end+10);
	uint64_t start = rd32(end+16), pos = start, stop = start + rd32(end+12);
	if (rd32(end+4) || count != rd16(end+8) || stop > (uint64_t)(size-len+i)) goto done;
	int extracted = 0;
	for (unsigned k = 0; k < count; k++) {
		uint8_t e[CENTRAL_ENTRY_SIZE];
		if (pos + sizeof(e) > stop || sceIoLseek(fd, pos, SEEK_SET) < 0 ||
		    read_bytes(fd, e, sizeof(e)) || rd32(e) != CENTRAL_SIGNATURE) goto done;
		unsigned n = rd16(e+28);
		pos += sizeof(e) + n + rd16(e+30) + rd16(e+32);
		if (pos > stop) goto done;
		char name[512];
		if (n >= sizeof(name)) continue;
		if (read_bytes(fd, name, n) || memchr(name, 0, n)) goto done;
		name[n] = 0;
		const char *base = strrchr(name, '/');
		base = base ? base + 1 : name;
		const char *dst = NULL;
		if (need_main && !strcasecmp(base, OBB_MAIN_NAME) && rd32(e+24) == OBB_MAIN_SIZE)
			dst = DATA_PATH "/" OBB_MAIN_NAME;
		else if (need_patch && !strcasecmp(base, OBB_PATCH_NAME) && rd32(e+24) == OBB_PATCH_SIZE)
			dst = DATA_PATH "/" OBB_PATCH_NAME;
		else for (unsigned j = 0; j < APK_FILE_COUNT; j++)
			if (!strcmp(name, apk_files[j].entry)) dst = apk_files[j].dest;
		if (!dst || plat_exists(dst)) continue;
		log_printf("[apk] extracting %s", dst);
		if (copy_member(fd, e, start, dst)) { log_printf("[apk] failed to extract %s", dst); goto done; }
		extracted++;
	}
	result = extracted;
done:
	free(tail);
	sceIoClose(fd);
	return result;
}
