#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <wchar.h>
#include <sys/stat.h>
#include <psp2/io/devctl.h>
#include <psp2/io/dirent.h>
#include <psp2/io/stat.h>

#include "bionic.h"
#include "log.h"
#include "plat.h"
#include "replace.h"
#include "prof.h"
#include "zahead.h"

/* ---- bionic numbers ---- */

#define BIONIC_ENOENT      2
#define BIONIC_ENOTDIR     20
#define BIONIC_EEXIST      17
#define BIONIC_EINVAL      22
#define BIONIC_ERANGE      34
#define BIONIC_ENOSYS      38
#define BIONIC_EOVERFLOW   75

/* bionic's open flags (ARM) */
#define B_O_ACCMODE    0x3
#define B_O_CREAT      0x40
#define B_O_EXCL       0x80
#define B_O_TRUNC      0x200
#define B_O_APPEND     0x400
#define B_O_DIRECTORY  0x4000

/* newlib's open flags on the Vita */
#define N_O_APPEND     0x8
#define N_O_CREAT      0x200
#define N_O_TRUNC      0x400
#define N_O_EXCL       0x800

#define S_IFMT_MASK    0xf000
#define S_IFDIR_BITS   0x4000

#define DEFAULT_MODE   0x1b6     /* 0666 */

/* The game's stdin, stdout and stderr: bionic's FILE[3], 0x54 bytes each.
 * The game only ever compares and passes their addresses. */
#define SF_SIZE 0x54
static uint8_t je___sF[3 * SF_SIZE];
#define GAME_STDIN   ((FILE *)&je___sF[0])
#define GAME_STDOUT  ((FILE *)&je___sF[SF_SIZE])
#define GAME_STDERR  ((FILE *)&je___sF[2 * SF_SIZE])

/* The streams of the game's stdout and stderr, and newlib's own, all end up
 * in the loader log. */
static int is_log_stream(FILE *fp)
{
	return fp == GAME_STDERR || fp == GAME_STDOUT || fp == stdout || fp == stderr;
}

/* newlib's stream for one of the game's three. */
static FILE *to_newlib(FILE *fp)
{
	if (fp == GAME_STDIN)
		return stdin;
	if (fp == GAME_STDOUT)
		return stdout;
	if (fp == GAME_STDERR)
		return stderr;
	return fp;
}

/* ---- errno ---- */

/* newlib's errno values that differ from bionic's, as bionic numbers. */
static int errno_to_bionic(int e)
{
	switch (e) {
	case 88:  return 38;     /* ENOSYS */
	case 90:  return 39;     /* ENOTEMPTY */
	case 91:  return 36;     /* ENAMETOOLONG */
	case 92:  return 40;     /* ELOOP */
	case 116: return 110;    /* ETIMEDOUT */
	case 134: return 95;     /* ENOTSUP */
	case 139: return 75;     /* EOVERFLOW */
	}
	return e;
}

static void fix_errno(void)
{
	errno = errno_to_bionic(errno);
}

/* ---- statistics and limits ---- */

static int fs_logging = 1;          /* the "[fs]" lines of stat, open, fopen... */
static int fs_inode_counter = 100;  /* fake inode numbers: every stat gets a new one */

/* The logging limits: the first n calls, then every 1024th. */
static int log_this(unsigned *counter, int first)
{
	unsigned n = (*counter)++;
	return (int)n < first || (n & 0x3ff) == 0;
}

static unsigned ftruncate_logged;
static unsigned opendir_logged;
static unsigned realpath_logged;
static unsigned mkdir_logged;
static unsigned stat_logged;
static unsigned dev_open_logged;
static unsigned open_logged;
static unsigned fopen_logged;

static int open_files;              /* FILEs open now */
static int open_files_max;          /* and the most at one time */

/* ---- the stdout logger ---- */

static int stdout_mutex_ready;
static plat_mutex_t stdout_mutex;
static char stdout_line[0x400];
static int stdout_len;

static void stdout_write(const char *buf, int n)
{
	if (!stdout_mutex_ready)
		stdout_mutex_ready = plat_mutex_init(&stdout_mutex, "je_stdout") == 0;
	plat_mutex_lock(&stdout_mutex);
	for (int i = 0; i < n; i++) {
		char c = buf[i];
		if (c == '\n') {
			stdout_line[stdout_len] = 0;
			if (stdout_len != 0) {
				log_printf("[stdout] %s", stdout_line);
				stdout_len = 0;
			}
		} else {
			int next = stdout_len + 1;
			if (stdout_len > 0x3fe) {
				stdout_line[stdout_len] = 0;
				log_printf("[stdout] %s", stdout_line);
				next = 1;
				stdout_len = 0;
			}
			stdout_line[stdout_len] = c;
			stdout_len = next;
		}
	}
	plat_mutex_unlock(&stdout_mutex);
}

/* ---- the current directory and paths ---- */

static char cwd[0x200] = "/data/jadeempire";

/* Cleans a path in place: drops "." and empty parts, resolves "..". A device
 * prefix ("ux0:") and a leading slash stay as they are. */
static void normalize_path(char *path)
{
	char *stack[128];
	int depth = 0;
	char *colon = strchr(path, ':');
	char *start = colon ? colon + 1 : path;
	if (*start == '/')
		start++;
	char *out = start;
	char *src = start;

	while (*src) {
		if (*src == '/') {
			src++;
			continue;
		}
		char *end = src;
		while (*end && *end != '/')
			end++;
		size_t n = end - src;
		if (n == 1 && src[0] == '.') {
			/* stays where it is */
		} else if (n == 2 && src[0] == '.' && src[1] == '.') {
			if (depth > 0)
				out = stack[--depth];
		} else {
			if (depth < 128)
				stack[depth++] = out;
			char *dst = out;
			if (out != start) {
				*out = '/';
				dst = out + 1;
			}
			memmove(dst, src, n);
			out = dst + n;
		}
		src = end;
	}
	*out = 0;
}

/* A clean absolute game path: relative paths start at the current directory,
 * backslashes become slashes. */
static void absolute_path(const char *path, char *out, size_t size)
{
	char tmp[0x400];
	char *p = tmp;

	if (*path == '/')
		snprintf(tmp, sizeof(tmp), "%s", path);
	else
		snprintf(tmp, sizeof(tmp), "%s/%s", cwd, path);
	for (; *p; p++)
		if (*p == '\\')
			*p = '/';
	normalize_path(tmp);
	snprintf(out, size, "%s", tmp[0] ? tmp : "/");
}

static char *map_path(const char *path, char *out, size_t size)
{
	char tmp[0x400];
	int n = 0;

	while (path[n] && n < 0x3ff) {
		tmp[n] = path[n] == '\\' ? '/' : path[n];
		n++;
	}
	tmp[n] = 0;

	char *colon = strchr(tmp, ':');
	char *slash;
	if (!colon || ((slash = strchr(tmp, '/')) != NULL && slash <= colon) || colon - tmp > 6) {
		if (tmp[0] == '/') {
			snprintf(out, size, "ux0:%s", tmp);
		} else {
			snprintf(out, size, "%s/%s", cwd, tmp);
			snprintf(tmp, sizeof(tmp), "%s", out);
			snprintf(out, size, "ux0:%s", tmp);
		}
	} else {
		snprintf(out, size, "%s", tmp);
	}
	normalize_path(out);
	colon = strchr(out, ':');
	if (colon && colon[1] == '/' && colon[2] != 0)
		memmove(colon + 1, colon + 2, strlen(colon + 2) + 1);
	return out;
}

void bionic_map_path(const char *path, char *out, int size)
{
	if (path)
		map_path(path, out, size);
}

/* A path of the game, mapped to the card; NULL stays NULL. */
#define MAP_PATH(var, path, buf) \
	const char *var = (path) ? map_path((path), (buf), sizeof(buf)) : NULL

/* ---- folders that are gone ---- */

#define GONE_MAX 32
#define GONE_PATH 0xc0

static int gone_enabled;
static plat_mutex_t gone_mutex;
static int gone_count;
static size_t gone_len[GONE_MAX];
static uint32_t gone_hits;
static char gone_path[GONE_MAX][GONE_PATH];

uint32_t fs_gone_hits(void)
{
	return gone_hits;
}

/* True when `path` is below a folder known to be missing. */
static int gone_check(const char *path)
{
	plat_mutex_lock(&gone_mutex);
	for (int i = 0; i < gone_count; i++) {
		size_t n = gone_len[i];
		if (strncmp(path, gone_path[i], n) == 0 && path[n] == '/') {
			plat_mutex_unlock(&gone_mutex);
			gone_hits++;
			return 1;
		}
	}
	plat_mutex_unlock(&gone_mutex);
	return 0;
}

/* Something is created at `path`: forget the missing folders that contain it
 * and those inside it. */
static void gone_forget(const char *path)
{
	size_t n = strlen(path);

	plat_mutex_lock(&gone_mutex);
	int i = 0;
	while (i < gone_count) {
		char *entry = gone_path[i];
		size_t len = gone_len[i];
		if ((strncmp(path, entry, len) == 0 && (path[len] == '/' || path[len] == 0)) ||
		    (strncmp(entry, path, n) == 0 && (entry[n] == '/' || entry[n] == 0))) {
			gone_count--;
			if (gone_count > i) {
				memcpy(entry, gone_path[gone_count], GONE_PATH);
				gone_len[i] = gone_len[gone_count];
			}
		} else {
			i++;
		}
	}
	plat_mutex_unlock(&gone_mutex);
}

/* `path` (a file on the card) could not be opened because it does not exist:
 * find the topmost missing folder above it and remember that. */
static void gone_note(const char *path)
{
	char dir[GONE_PATH];
	struct stat st;

	if (!gone_enabled || gone_count >= GONE_MAX)
		return;
	snprintf(dir, sizeof(dir), "%s", path);
	char *slash = strrchr(dir, '/');
	if (!slash)
		return;
	*slash = 0;
	if (stat(dir, &st) == 0 && (st.st_mode & S_IFMT_MASK) == S_IFDIR_BITS)
		return;

	/* the folder is missing: walk up to the first one that exists */
	long floor = 1;
	char *colon = strchr(dir, ':');
	if (colon)
		floor = colon + 1 - dir;
	do {
		slash = strrchr(dir, '/');
		if (!slash || slash - dir <= floor)
			goto record;
		*slash = 0;
	} while (stat(dir, &st) != 0 || (st.st_mode & S_IFMT_MASK) != S_IFDIR_BITS);
	*slash = '/';

record:
	plat_mutex_lock(&gone_mutex);
	for (int i = 0; i < gone_count; i++) {
		if (strcmp(gone_path[i], dir) == 0) {
			plat_mutex_unlock(&gone_mutex);
			return;
		}
	}
	if (gone_count < GONE_MAX) {
		snprintf(gone_path[gone_count], GONE_PATH, "%s", dir);
		gone_len[gone_count] = strlen(gone_path[gone_count]);
		gone_count++;
	}
	plat_mutex_unlock(&gone_mutex);
	log_printf("[fs] %s does not exist: reads below it now fail without asking the card", dir);
}

/* ---- the OBB block cache ---- */

#define OBB_BLOCK       0x10000     /* cache block: 64 KB */
#define OBB_SLOTS       192         /* 12 MB of cache (zahead.c's helper reads ahead into it) */
#define OBB_READAHEAD   4           /* blocks loaded at once for sequential reads */
#define OBB_FILES       32          /* registered FILEs */
#define FILE_BUFFER_SIZE (64 * 1024)    /* stdio buffer of the files that are not OBBs */
#define OBB_NAMES       4           /* distinct OBB files */
#define OBB_NAME_SIZE   0x100

enum { SLOT_FREE = 0, SLOT_LOADING = 1, SLOT_VALID = 2 };

typedef struct {
	uint32_t state;
	int obb;            /* index in obb_names */
	uint32_t length;    /* valid bytes in the block (the last one can be short) */
	uint32_t pad;
	uint64_t offset;    /* of the block in the file, a multiple of OBB_BLOCK */
	uint32_t stamp;     /* LRU clock at the last use */
	uint8_t *data;      /* 64 KB, allocated on first use */
} obb_slot_t;

/* A FILE opened for reading on an OBB: its descriptor, position and size
 * are tracked here, the data comes through the cache. */
typedef struct {
	FILE *file;         /* NULL: free entry */
	int fd;
	int obb;
	uint32_t eof;
	uint64_t pos;
	uint64_t size;
	uint64_t next_block;    /* the block a sequential reader needs next */
} obb_file_t;

static int obb_enabled;
static plat_mutex_t obb_mutex;
static obb_slot_t obb_slots[OBB_SLOTS];
static uint32_t obb_clock;
static obb_file_t obb_files[OBB_FILES];
static char obb_names[OBB_NAMES][OBB_NAME_SIZE];
static uint64_t obb_sizes[OBB_NAMES];
static int obb_fds[OBB_NAMES];         /* the helper's own descriptors (obb_read_at), 0: not open */

#define OBB_RECENT 8
typedef struct {
	int thid;
	const uint8_t *dst;
	uint32_t len;
	int obb;
	uint64_t pos;
} obb_recent_t;
static obb_recent_t obb_recent[OBB_RECENT];
static uint32_t obb_recent_next;

static obb_file_t *obb_lookup(FILE *fp)
{
	if (!fp)
		return NULL;
	for (int i = 0; i < OBB_FILES; i++)
		if (fp == obb_files[i].file)
			return &obb_files[i];
	return NULL;
}

/* The valid slot that holds the block of `obb` at `offset`, or -1. */
static int obb_find(int obb, uint64_t offset)
{
	for (int i = 0; i < OBB_SLOTS; i++) {
		if (obb_slots[i].state == SLOT_VALID && obb_slots[i].obb == obb &&
		    obb_slots[i].offset == offset)
			return i;
	}
	return -1;
}

/* Whether another thread is loading that block right now. */
static int obb_loading(int obb, uint64_t offset)
{
	for (int i = 0; i < OBB_SLOTS; i++) {
		if (obb_slots[i].state == SLOT_LOADING && obb_slots[i].obb == obb &&
		    obb_slots[i].offset == offset)
			return 1;
	}
	return 0;
}

/* A slot to load a block into: a free one, else the least recently used
 * valid one. NULL when every slot is being loaded. */
static obb_slot_t *obb_victim(void)
{
	obb_slot_t *oldest = NULL;

	for (int i = 0; i < OBB_SLOTS; i++) {
		obb_slot_t *s = &obb_slots[i];
		if (s->state == SLOT_LOADING)
			continue;
		if (s->state == SLOT_FREE)
			return s;
		if (!oldest || s->stamp < oldest->stamp)
			oldest = s;
	}
	return oldest;
}

/* Reads from the card at `pos`, until `len` bytes or the end of the file;
 * counts what the card gave and how long it took. */
static int card_read(obb_file_t *f, uint8_t *buf, size_t len, uint64_t pos)
{
	size_t got = 0;
	uint64_t t0 = plat_time_us();

	while (got < len) {
		ssize_t n = pread(f->fd, buf + got, len - got, (off_t)pos + got);
		if (n < 1)
			break;
		got += n;
	}
	uint64_t dt = plat_time_us() - t0;
	g_io.card_us += dt;
	g_io.card_bytes += got;
	g_io.card_reads++;
	if ((dt >> 32) != 0 || (uint32_t)dt > g_io.card_slowest_us)
		g_io.card_slowest_us = (uint32_t)dt;
	return got;
}

static size_t obb_read(obb_file_t *f, uint8_t *dst, size_t want)
{
	if ((int64_t)f->pos >= (int64_t)f->size) {
		f->eof = 1;
		return 0;
	}
	uint64_t left = f->size - f->pos;
	size_t total = left < want ? (size_t)left : want;
	size_t done = 0;

	plat_mutex_lock(&obb_mutex);
	while (done < total) {
		uint64_t at = f->pos + done;
		uint64_t block = at & ~(uint64_t)(OBB_BLOCK - 1);
		size_t remaining = total - done;
		int idx = obb_find(f->obb, block);

		if (idx >= 0) {
			g_io.obb_hits++;
			goto use_slot;
		}
		/* another thread (zahead.c's helper) is loading it: wait for that
		 * rather than read it a second time (up to 300 ms) */
		if (obb_loading(f->obb, block)) {
			int waited = 0;
			while (waited < 1500 && obb_loading(f->obb, block)) {
				plat_mutex_unlock(&obb_mutex);
				plat_sleep_us(200);
				plat_mutex_lock(&obb_mutex);
				waited++;
			}
			g_io.obb_waits++;
			idx = obb_find(f->obb, block);
			if (idx >= 0) {
				g_io.obb_hits++;
				goto use_slot;
			}
		}
		if (remaining >= OBB_BLOCK) {
			/* a big read: straight from the card, and the next block is
			 * the one after what was read */
			plat_mutex_unlock(&obb_mutex);
			int n = card_read(f, dst + done, remaining, at);
			plat_mutex_lock(&obb_mutex);
			if (n > 0)
				done += n;
			g_io.obb_direct++;
			f->next_block = (f->pos + done + (OBB_BLOCK - 1)) & ~(uint64_t)(OBB_BLOCK - 1);
			break;
		}

		/* how many blocks to load: the ones the request touches, or the
		 * read-ahead when the reader is sequential or asks for a lot */
		uint32_t span = (uint32_t)(remaining + (OBB_BLOCK - 1) + (at - block));
		uint32_t blocks = OBB_READAHEAD;
		if (f->next_block != block && span < 0x50000)
			blocks = span >> 16;
		if (blocks == 0)
			goto direct;

		uint64_t last_block = (f->size - 1) & ~(uint64_t)(OBB_BLOCK - 1);
		if ((int64_t)block > (int64_t)last_block)
			goto direct;

		/* claim slots for the blocks, stopping at the end of the file, at a
		 * block that is cached already, or when no slot is left */
		obb_slot_t *chosen[OBB_READAHEAD + 1];
		int count = 0;
		uint64_t b = block;
		for (;;) {
			obb_slot_t *s = obb_victim();
			if (!s)
				break;
			s->state = SLOT_LOADING;
			s->obb = f->obb;
			s->offset = b;
			chosen[count++] = s;
			if (count >= (int)blocks)
				break;
			b += OBB_BLOCK;
			if ((int64_t)b > (int64_t)last_block)
				break;
			if (obb_find(f->obb, b) >= 0 || obb_loading(f->obb, b))
				break;
		}
		if (count == 0)
			goto direct;

		/* load them without holding the lock */
		plat_mutex_unlock(&obb_mutex);
		int ok = 1;
		for (int i = 0; i < count; i++) {
			if (!chosen[i]->data) {
				chosen[i]->data = malloc(OBB_BLOCK);
				if (!chosen[i]->data)
					ok = 0;
			}
		}
		size_t asked = (size_t)count << 16;
		int got;
		if (count == 1 && ok) {
			got = card_read(f, chosen[0]->data, OBB_BLOCK, block);
		} else {
			got = -1;
			if (ok) {
				uint8_t *tmp = malloc(asked);
				if (tmp) {
					got = card_read(f, tmp, asked, block);
					size_t off = 0;
					for (int i = 0; i < count; i++) {
						if (got <= (int)off)
							break;
						int piece = got - off;
						if (piece > 0xffff)
							piece = OBB_BLOCK;
						memcpy(chosen[i]->data, tmp + off, piece);
						off += OBB_BLOCK;
					}
					free(tmp);
				}
			}
		}
		plat_mutex_lock(&obb_mutex);

		/* publish the blocks that came in whole (the last block of the file
		 * is whole when it is as long as the file says) */
		uint32_t clock = obb_clock;
		int published = 0;
		int remain = got;
		b = block;
		for (int i = 0; i < count; i++) {
			int need = (int64_t)b >= (int64_t)last_block ?
				   (int)((uint32_t)f->size - (uint32_t)last_block) : OBB_BLOCK;
			obb_slot_t *s = chosen[i];
			if (remain < need || obb_find(f->obb, b) >= 0) {
				s->state = SLOT_FREE;
			} else {
				clock++;
				g_io.obb_blocks++;
				s->state = SLOT_VALID;
				s->obb = f->obb;
				s->length = remain > 0xffff ? OBB_BLOCK : remain;
				s->offset = b;
				s->stamp = clock;
				published = 1;
			}
			b += OBB_BLOCK;
			remain -= OBB_BLOCK;
		}
		if (published)
			obb_clock = clock;

		idx = obb_find(f->obb, block);
		if (idx < 0)
			goto direct;

use_slot:
		{
			obb_slot_t *s = &obb_slots[idx];
			uint32_t in_block = (uint32_t)(at - block);

			s->stamp = ++obb_clock;
			f->next_block = block + OBB_BLOCK;
			if (s->length <= in_block)
				break;
			size_t n = s->length - in_block;
			if (n > remaining)
				n = remaining;
			memcpy(dst + done, s->data + in_block, n);
			done += n;
			continue;
		}

direct:
		/* a small read the cache cannot take: straight from the card */
		plat_mutex_unlock(&obb_mutex);
		int n = card_read(f, dst + done, remaining, at);
		plat_mutex_lock(&obb_mutex);
		if (n > 0)
			done += n;
		g_io.obb_direct++;
		break;
	}
	plat_mutex_unlock(&obb_mutex);

	f->pos += done;
	if (done < want)
		f->eof = 1;
	return done;
}

/* Where the `len` bytes at `ptr` came from, when this thread read them
 * from an OBB lately: 1 and *obb, *pos (the file offset of ptr[0]). */
int obb_where(const void *ptr, uint32_t len, int *obb, uint64_t *pos)
{
	const uint8_t *p = ptr;
	int thid = plat_thread_id(), found = 0;

	if (!obb_enabled || len == 0)
		return 0;
	plat_mutex_lock(&obb_mutex);
	for (uint32_t i = 0; i < OBB_RECENT; i++) {
		obb_recent_t *r = &obb_recent[(obb_recent_next - 1 - i) % OBB_RECENT];
		if (r->len != 0 && r->thid == thid && p >= r->dst && p + len <= r->dst + r->len) {
			*obb = r->obb;
			*pos = r->pos + (uint64_t)(p - r->dst);
			found = 1;
			break;
		}
	}
	plat_mutex_unlock(&obb_mutex);
	return found;
}

int obb_read_at(int obb, uint64_t pos, void *dst, uint32_t len, uint64_t *hint)
{
	if (!obb_enabled || obb < 0 || obb >= OBB_NAMES || !obb_names[obb][0] || pos >= obb_sizes[obb])
		return 0;
	if (obb_fds[obb] <= 0) {
		int fd = open(obb_names[obb], O_RDONLY);
		if (fd <= 0)
			return 0;
		plat_mutex_lock(&obb_mutex);
		if (obb_fds[obb] <= 0) {
			obb_fds[obb] = fd;
			fd = -1;
		}
		plat_mutex_unlock(&obb_mutex);
		if (fd > 0)
			close(fd);
	}
	obb_file_t tmp;
	memset(&tmp, 0, sizeof(tmp));
	tmp.fd = obb_fds[obb];
	tmp.obb = obb;
	tmp.pos = pos;
	tmp.size = obb_sizes[obb];
	tmp.next_block = *hint;
	size_t got = obb_read(&tmp, dst, len);
	*hint = tmp.next_block;
	return (int)got;
}

/* ---- FILE functions ---- */

FILE *je_fopen(const char *path, const char *mode)
{
	char buf[0x400];
	MAP_PATH(mapped, path, buf);
	int reading = 0;
	FILE *fp;

	if (!mode || mode[0] != 'r' || strchr(mode, '+')) {
		log_set_last_file(path);
		fp = fopen(mapped, mode);
		if (!fp) {
			fix_errno();
			goto failed;
		}
	} else {
		if (gone_count != 0 && gone_check(mapped)) {
			errno = BIONIC_ENOENT;
			return NULL;
		}
		reading = 1;
		log_set_last_file(path);
		fp = fopen(mapped, mode);
		if (!fp) {
			fix_errno();
			if (errno == BIONIC_ENOENT)
				gone_note(mapped);
			goto failed;
		}
	}

	open_files++;
	if (open_files > open_files_max)
		open_files_max = open_files;

	/* an OBB opened for reading goes through the block cache */
	size_t len = strlen(mapped);
	if (obb_enabled && len > 4 && strcasecmp(mapped + len - 4, ".obb") == 0 &&
	    mode[0] == 'r' && !strchr(mode, '+')) {
		int fd = fileno(fp);
		if (fd >= 0) {
			off_t size = lseek(fd, 0, SEEK_END);
			if (size >= 0 && lseek(fd, 0, SEEK_SET) >= 0) {
				int obb = -1;

				plat_mutex_lock(&obb_mutex);
				for (int i = 0; i < OBB_NAMES; i++) {
					if (obb_names[i][0] && strcmp(obb_names[i], mapped) == 0) {
						obb = i;
						break;
					}
				}
				if (obb < 0) {
					for (int i = 0; i < OBB_NAMES; i++) {
						if (!obb_names[i][0]) {
							snprintf(obb_names[i], OBB_NAME_SIZE, "%s", mapped);
							obb = i;
							break;
						}
					}
				}
				obb_file_t *f = NULL;
				if (obb >= 0) {
					for (int i = 0; i < OBB_FILES; i++) {
						if (!obb_files[i].file) {
							f = &obb_files[i];
							break;
						}
					}
				}
				if (obb >= 0)
					obb_sizes[obb] = (uint64_t)size;
				if (f) {
					f->fd = fd;
					f->obb = obb;
					f->eof = 0;
					f->size = size;
					f->pos = 0;
					f->next_block = ~(uint64_t)0;
					f->file = fp;
					plat_mutex_unlock(&obb_mutex);
					/* the cache does the buffering */
					setvbuf(fp, NULL, _IONBF, 0);
				} else {
					plat_mutex_unlock(&obb_mutex);
				}
			}
		}
	}

	if (!obb_lookup(fp))
		setvbuf(fp, NULL, _IOFBF, FILE_BUFFER_SIZE);

	if (!reading && gone_count != 0)
		gone_forget(mapped);
	if (!fs_logging)
		return fp;
	if (log_this(&fopen_logged, 400))
		log_printf("[fs] fopen(\"%s\", \"%s\") -> %s%s", path, mode, "ok", "");
	return fp;

failed:
	if (!log_this(&fopen_logged, 400))
		return NULL;
	log_printf("[fs] fopen(\"%s\", \"%s\") -> %s%s", path, mode, "FAILED errno=",
		   errno == BIONIC_ENOENT ? "ENOENT" : strerror(errno));
	return NULL;
}

FILE *je_freopen(const char *path, const char *mode, FILE *fp)
{
	char buf[0x400];

	if (!path)
		return freopen(NULL, mode, to_newlib(fp));
	const char *mapped = map_path(path, buf, sizeof(buf));
	return freopen(mapped, mode, to_newlib(fp));
}

FILE *je_fdopen(int fd, const char *mode)
{
	return fdopen(fd, mode);
}

int je_fclose(FILE *fp)
{
	if (!fp)
		return -1;
	if (fp == GAME_STDERR || fp == GAME_STDOUT || fp == GAME_STDIN ||
	    fp == stdout || fp == stderr)
		return 0;
	open_files--;
	for (int i = 0; i < OBB_FILES; i++) {
		if (fp == obb_files[i].file) {
			plat_mutex_lock(&obb_mutex);
			obb_files[i].file = NULL;
			plat_mutex_unlock(&obb_mutex);
			break;
		}
	}
	return fclose(fp);
}

size_t je_fread(void *ptr, size_t size, size_t count, FILE *fp)
{
	size_t items;
	uint64_t bytes;

	if (!fp)
		return 0;
	g_io_activity++;
	if (fp == GAME_STDERR || fp == GAME_STDOUT || fp == GAME_STDIN ||
	    fp == stdout || fp == stderr)
		return 0;
	if (size == 0 || count == 0)
		return 0;               /* nothing to read: skip the timing (two clock readings) */

	uint64_t t0 = plat_time_us();
	int phase = prof_phase_set(PH_FILE);
	obb_file_t *f = obb_lookup(fp);
	if (f) {
		if (size == 0) {
			items = 0;
			bytes = 0;
		} else {
			uint64_t at = f->pos;
			items = obb_read(f, ptr, size * count) / size;
			bytes = (uint64_t)items * size;
			if (bytes != 0 && zahead_follows_obb()) {
				plat_mutex_lock(&obb_mutex);
				obb_recent_t *r = &obb_recent[obb_recent_next++ % OBB_RECENT];
				r->thid = plat_thread_id();
				r->dst = ptr;
				r->len = (uint32_t)bytes;
				r->obb = f->obb;
				r->pos = at;
				plat_mutex_unlock(&obb_mutex);
			}
		}
	} else {
		items = fread(ptr, size, count, fp);
		bytes = (uint64_t)items * size;
	}
	if (phase >= 0)
		g_phase = phase;
	g_io.game_read_us += plat_time_us() - t0;
	g_io.game_read_bytes += bytes;
	g_io.game_read_calls++;
	return items;
}

size_t je_fwrite(const void *ptr, size_t size, size_t count, FILE *fp)
{
	if (is_log_stream(fp)) {
		stdout_write(ptr, count * size);
		return count;
	}
	size_t n = fwrite(ptr, size, count, fp == GAME_STDIN ? stdin : fp);
	if (n != count)
		fix_errno();
	return n;
}

/* A position change on a registered OBB FILE: the new position, or an
 * error (EINVAL) for a bad whence or a position before the start. */
static int obb_seek(obb_file_t *f, int32_t offset, int whence)
{
	int64_t pos = offset;

	if (whence != SEEK_SET) {
		int64_t base;
		if (whence == SEEK_CUR)
			base = f->pos;
		else if (whence == SEEK_END)
			base = f->size;
		else
			goto invalid;
		if (base < 0)
			goto invalid;
		pos += base;
	}
	if (pos < 0)
		goto invalid;
	f->pos = pos;
	f->eof = 0;
	return 0;

invalid:
	errno = BIONIC_EINVAL;
	return -1;
}

int je_fseeko(FILE *fp, off_t offset, int whence)
{
	if (!fp)
		return -1;
	obb_file_t *f = obb_lookup(fp);
	if (f)
		return obb_seek(f, offset, whence);
	return fseeko(to_newlib(fp), offset, whence);
}

int je_fseek(FILE *fp, long offset, int whence)
{
	if (!fp)
		return -1;
	obb_file_t *f = obb_lookup(fp);
	if (f)
		return obb_seek(f, offset, whence);
	return fseek(to_newlib(fp), offset, whence);
}

off_t je_ftello(FILE *fp)
{
	if (!fp)
		return -1;
	obb_file_t *f = obb_lookup(fp);
	if (f)
		return (off_t)f->pos;
	return ftello(to_newlib(fp));
}

long je_ftell(FILE *fp)
{
	if (!fp)
		return -1;
	obb_file_t *f = obb_lookup(fp);
	if (f)
		return (long)f->pos;
	return ftell(to_newlib(fp));
}

int je_fflush(FILE *fp)
{
	if (fp == GAME_STDERR || fp == GAME_STDOUT || fp == NULL)
		return 0;
	if (fp == stdout || fp == stderr)
		return 0;
	return fflush(fp == GAME_STDIN ? stdin : fp);
}

int je_fgetc(FILE *fp)
{
	if (fp == GAME_STDIN)
		return EOF;
	if (fp) {
		obb_file_t *f = obb_lookup(fp);
		if (f) {
			uint8_t c;
			if (obb_read(f, &c, 1) == 1)
				return c;
			return EOF;
		}
		fp = to_newlib(fp);
	}
	return getc(fp);
}

int je_getc(FILE *fp)
{
	return je_fgetc(fp);
}

char *je_fgets(char *s, int size, FILE *fp)
{
	if (fp == GAME_STDIN)
		return NULL;
	return fgets(s, size, to_newlib(fp));
}

int je_ungetc(int c, FILE *fp)
{
	return ungetc(c, to_newlib(fp));
}

int je_fputc(int c, FILE *fp)
{
	if (is_log_stream(fp)) {
		char ch = c;
		stdout_write(&ch, 1);
		return c & 0xff;
	}
	return fputc(c, fp == GAME_STDIN ? stdin : fp);
}

int je_putc(int c, FILE *fp)
{
	if (is_log_stream(fp)) {
		char ch = c;
		stdout_write(&ch, 1);
		return c & 0xff;
	}
	return fputc(c, fp == GAME_STDIN ? stdin : fp);
}

int je_fputs(const char *s, FILE *fp)
{
	if (is_log_stream(fp)) {
		stdout_write(s, strlen(s));
		return 1;
	}
	return fputs(s, fp == GAME_STDIN ? stdin : fp);
}

wint_t je_fputwc(wchar_t wc, FILE *fp)
{
	if (is_log_stream(fp)) {
		char ch = (unsigned)wc > 0x7f ? '?' : (char)wc;
		stdout_write(&ch, 1);
		return wc;
	}
	return fputwc(wc, fp == GAME_STDIN ? stdin : fp);
}

int je_feof(FILE *fp)
{
	if (fp == GAME_STDIN)
		return 1;
	obb_file_t *f = obb_lookup(fp);
	if (f)
		return f->eof;
	return (to_newlib(fp)->_flags & 0x20) != 0;     /* __SEOF */
}

int je_ferror(FILE *fp)
{
	if (obb_lookup(fp))
		return 0;
	return (to_newlib(fp)->_flags & 0x40) != 0;     /* __SERR */
}

void je_clearerr(FILE *fp)
{
	obb_file_t *f = obb_lookup(fp);
	if (f) {
		f->eof = 0;
		return;
	}
	to_newlib(fp)->_flags &= ~(0x20 | 0x40);        /* __SEOF, __SERR */
}

void je_rewind(FILE *fp)
{
	if (fp) {
		obb_file_t *f = obb_lookup(fp);
		if (f) {
			f->pos = 0;
			f->eof = 0;
			return;
		}
		fp = to_newlib(fp);
	}
	rewind(fp);
}

int je_fileno(FILE *fp)
{
	if (fp == GAME_STDIN)
		return 0;
	if (fp == GAME_STDOUT)
		return 1;
	if (fp == GAME_STDERR)
		return 2;
	return fileno(fp);
}

int je_setvbuf(FILE *fp, char *buf, int mode, size_t size)
{
	if (fp == GAME_STDERR || fp == GAME_STDOUT || fp == GAME_STDIN ||
	    fp == stdout || fp == stderr)
		return 0;
	if (fp && obb_lookup(fp))
		return 0;       /* the cache does the buffering */
	return setvbuf(fp, buf, mode, size);
}

void je_setlinebuf(FILE *fp)
{
	je_setvbuf(fp, NULL, _IOLBF, 0);
}

void je_setbuffer(FILE *fp, char *buf, size_t size)
{
	je_setvbuf(fp, buf, buf == NULL ? _IONBF : _IOFBF, size);
}

void je_setbuf(FILE *fp, char *buf)
{
	je_setvbuf(fp, buf, buf == NULL ? _IONBF : _IOFBF, 0x400);
}

int je_fgetpos(FILE *fp, fpos_t *pos)
{
	return fgetpos(to_newlib(fp), pos);
}

int je_fsetpos(FILE *fp, const fpos_t *pos)
{
	return fsetpos(to_newlib(fp), pos);
}

int je_vfscanf(FILE *fp, const char *fmt, va_list ap)
{
	if (fp == GAME_STDIN)
		return -1;
	return vfscanf(to_newlib(fp), fmt, ap);
}

int je_fscanf(FILE *fp, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (fp == GAME_STDIN)
		return -1;
	va_start(ap, fmt);
	n = vfscanf(to_newlib(fp), fmt, ap);
	va_end(ap);
	return n;
}

int je_vfprintf(FILE *fp, const char *fmt, va_list ap)
{
	if (is_log_stream(fp)) {
		char buf[0x800];
		int n = vsnprintf(buf, sizeof(buf), fmt, ap);
		stdout_write(buf, n < 0 ? 0 : n > 0x7ff ? 0x7ff : n);
		return n;
	}
	return vfprintf(fp == GAME_STDIN ? stdin : fp, fmt, ap);
}

int je_vprintf(const char *fmt, va_list ap)
{
	return je_vfprintf(stdout, fmt, ap);
}

int je_printf(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = je_vfprintf(stdout, fmt, ap);
	va_end(ap);
	return n;
}

int je_fprintf(FILE *fp, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = je_vfprintf(fp, fmt, ap);
	va_end(ap);
	return n;
}

int je_putchar(int c)
{
	char ch = c;
	stdout_write(&ch, 1);
	return c;
}

int je_puts(const char *s)
{
	stdout_write(s, strlen(s));
	stdout_write("\n", 1);
	return 1;
}

void je_perror(const char *s)
{
	log_printf("[perror] %s: %s", s ? s : "", strerror(errno));
}

/* ---- file descriptors ---- */

int je_open(const char *path, int flags, ...)
{
	char buf[0x400];
	unsigned mode = DEFAULT_MODE;
	struct stat st;
	int fd;

	if (flags & B_O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = va_arg(ap, unsigned);
		va_end(ap);
	}
	MAP_PATH(mapped, path, buf);

	/* nothing here is a device or a /proc file */
	if (strncmp(path, "/dev/", 5) == 0 || strncmp(path, "/proc/", 6) == 0) {
		if (log_this(&dev_open_logged, 20))
			log_printf("[fs] open(\"%s\") -> refused (no such device here)", path);
		errno = BIONIC_ENOENT;
		return -1;
	}

	unsigned writes = flags & (B_O_ACCMODE | B_O_CREAT | B_O_TRUNC | B_O_APPEND);
	if (writes == 0 && gone_count != 0 && gone_check(mapped)) {
		errno = BIONIC_ENOENT;
		return -1;
	}
	if (flags & B_O_DIRECTORY) {
		if (stat(mapped, &st) < 0 || (st.st_mode & S_IFMT_MASK) != S_IFDIR_BITS) {
			errno = BIONIC_ENOTDIR;
			return -1;
		}
	}
	log_set_last_file(path);

	int native = flags & B_O_ACCMODE;
	if (flags & B_O_CREAT)
		native |= N_O_CREAT;
	if (flags & B_O_EXCL)
		native |= N_O_EXCL;
	if (flags & B_O_TRUNC)
		native |= N_O_TRUNC;
	if (flags & B_O_APPEND) {
		fd = open(mapped, native | N_O_APPEND, mode);
		if (fd < 0) {
			fix_errno();
			goto failed;
		}
		goto created;
	}
	fd = open(mapped, native, mode);
	if (fd < 0) {
		fix_errno();
		if (writes == 0 && errno == BIONIC_ENOENT)
			gone_note(mapped);
		goto failed;
	}
	if (writes == 0)
		goto opened;

created:
	/* something now exists there */
	if (gone_count != 0 && mapped)
		gone_forget(mapped);
opened:
	if (!fs_logging)
		return fd;
	if (log_this(&open_logged, 400))
		log_printf("[fs] open(\"%s\", 0x%x) -> %d%s", path, flags, fd, "");
	return fd;

failed:
	if (log_this(&open_logged, 400))
		log_printf("[fs] open(\"%s\", 0x%x) -> %d%s", path, flags, fd, " FAILED");
	return fd;
}

int je_creat(const char *path, mode_t mode)
{
	return je_open(path, 0x241, mode);
}

int je_close(int fd)
{
	if ((unsigned)fd < 3)
		return 0;
	return close(fd);
}

int je_dup(int fd)
{
	return dup(fd);
}

int je_dup2(int oldfd, int newfd)
{
	errno = BIONIC_ENOSYS;
	return -1;
}

int je_fsync(int fd)
{
	return 0;
}

/* chmod, chown, flock and the like: nothing to do on the card. */
int je_stub_ok(void)
{
	return 0;
}

/* chroot, link, symlink */
int je_stub_enosys(void)
{
	errno = BIONIC_ENOSYS;
	return -1;
}

ssize_t je_readlink(const char *path, char *buf, size_t size)
{
	errno = BIONIC_EINVAL;
	return -1;
}

int je_utimes(const char *path, const void *times)
{
	return 0;
}

ssize_t je_read(int fd, void *buf, size_t count)
{
	ssize_t n = fd;     /* stdin gives nothing */

	g_io_activity++;
	if (fd != 0) {
		uint64_t t0 = plat_time_us();
		int phase = prof_phase_set(PH_FILE);
		n = read(fd, buf, count);
		if (phase >= 0)
			g_phase = phase;
		g_io.game_read_us += plat_time_us() - t0;
		if (n > 0) {
			g_io.game_read_bytes += n;
			g_io.game_read_calls++;
			return n;
		}
		g_io.game_read_calls++;
		if (n != 0)
			fix_errno();
	}
	return n;
}

ssize_t je_write(int fd, const void *buf, size_t count)
{
	if (fd == 1 || fd == 2) {
		stdout_write(buf, count);
		return count;
	}
	ssize_t n = write(fd, buf, count);
	if (n < 0)
		fix_errno();
	return n;
}

ssize_t je_pread64(int fd, void *buf, size_t count, int64_t offset)
{
	g_io_activity++;
	uint64_t t0 = plat_time_us();
	int phase = prof_phase_set(PH_FILE);
	ssize_t n = pread(fd, buf, count, (off_t)offset);
	if (phase >= 0)
		g_phase = phase;
	uint64_t dt = plat_time_us() - t0;
	g_io.game_read_us += dt;
	g_io.card_us += dt;
	g_io.card_reads++;
	if (n > 0) {
		g_io.game_read_bytes += n;
		g_io.card_bytes += n;
	}
	g_io.game_read_calls++;
	if (n < 0)
		fix_errno();
	return n;
}

ssize_t je_pread(int fd, void *buf, size_t count, off_t offset)
{
	return je_pread64(fd, buf, count, offset);
}

ssize_t je_pwrite64(int fd, const void *buf, size_t count, int64_t offset)
{
	ssize_t n = pwrite(fd, buf, count, (off_t)offset);
	if (n < 0)
		fix_errno();
	return n;
}

ssize_t je_pwrite(int fd, const void *buf, size_t count, off_t offset)
{
	ssize_t n = pwrite(fd, buf, count, offset);
	if (n < 0)
		fix_errno();
	return n;
}

/* lseek64 for offsets that fit in 32 bits (the card's files do); the
 * result is returned as 64 bits. */
int64_t je_lseek64(int fd, int64_t offset, int whence)
{
	if (offset > INT32_MIN && offset <= INT32_MAX)
		return lseek(fd, (off_t)offset, whence);
	errno = BIONIC_EOVERFLOW;
	return -1;
}

int je_ftruncate(int fd, off_t length)
{
	if (log_this(&ftruncate_logged, 10))
		log_printf("[fs] ftruncate(%d, %ld) not supported, ignored", fd, (long)length);
	return 0;
}

int je_ftruncate64(int fd, int64_t length)
{
	if (log_this(&ftruncate_logged, 10))
		log_printf("[fs] ftruncate(%d, %ld) not supported, ignored", fd, (long)length);
	return 0;
}

int je_truncate(const char *path, off_t length)
{
	char buf[0x400];
	SceIoStat st;
	MAP_PATH(mapped, path, buf);

	memset(&st, 0, sizeof(st));
	st.st_size = length;
	int ret = sceIoChstat(mapped, &st, SCE_CST_SIZE);
	return ret >> 31;
}

/* ---- stat ---- */

/* bionic's struct stat on ARM (stat64), 0x68 bytes. */
typedef struct {
	uint64_t st_dev;
	uint32_t pad0;
	uint32_t st_ino32;
	uint32_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;
	uint32_t st_gid;
	uint64_t st_rdev;
	uint32_t pad3[2];
	int64_t st_size;
	uint32_t st_blksize;
	uint32_t pad4;
	int64_t st_blocks;
	uint32_t st_atime_sec, st_atime_nsec;
	uint32_t st_mtime_sec, st_mtime_nsec;
	uint32_t st_ctime_sec, st_ctime_nsec;
	uint64_t st_ino;
} bionic_stat_t;
_Static_assert(sizeof(bionic_stat_t) == 0x68, "bionic stat is 0x68 bytes");

/* Fills bionic's stat from newlib's. Everything the card does not know is
 * zero; link count 1; every call hands out a new inode number. */
static void fill_bionic_stat(bionic_stat_t *out, const struct stat *st)
{
	memset(out, 0, sizeof(*out));
	out->st_dev = 1;
	out->st_ino32 = fs_inode_counter;
	out->st_ino = fs_inode_counter;
	fs_inode_counter++;
	out->st_mode = st->st_mode;
	out->st_nlink = 1;
	out->st_size = (int32_t)st->st_size;
	out->st_blksize = 0x1000;
	out->st_blocks = (int32_t)((int32_t)st->st_size + 0x1ff) / 512;
	out->st_atime_sec = st->st_atime;
	out->st_mtime_sec = st->st_mtime;
	out->st_ctime_sec = st->st_ctime;
}

int je_fstat(int fd, bionic_stat_t *out)
{
	struct stat st;

	if ((unsigned)fd < 3) {
		memset(out, 0, sizeof(*out));
		out->st_mode = 0x21b6;      /* a character device, rw-rw-rw- */
		return 0;
	}
	int ret = fstat(fd, &st);
	if (ret != 0) {
		fix_errno();
		return ret;
	}
	fill_bionic_stat(out, &st);
	return 0;
}

int je_stat(const char *path, bionic_stat_t *out)
{
	char buf[0x400];
	struct stat st;
	MAP_PATH(mapped, path, buf);
	int ret;

	if (gone_count != 0 && gone_check(mapped)) {
		errno = BIONIC_ENOENT;
		return -1;
	}
	ret = stat(mapped, &st);
	if (ret == 0)
		fill_bionic_stat(out, &st);
	else
		fix_errno();
	if (fs_logging && log_this(&stat_logged, 200)) {
		const char *kind = "";
		if (ret == 0)
			kind = (st.st_mode & S_IFMT_MASK) == S_IFDIR_BITS ? " dir" : " file";
		log_printf("[fs] stat(\"%s\") -> %d%s", path, ret, kind);
	}
	return ret;
}

int je_lstat(const char *path, bionic_stat_t *out)
{
	return je_stat(path, out);
}

int je_fstatat(int dirfd, const char *path, bionic_stat_t *out, int flags)
{
	return je_stat(path, out);
}

int je_access(const char *path, int mode)
{
	char buf[0x400];
	struct stat st;
	MAP_PATH(mapped, path, buf);

	if (gone_count != 0 && gone_check(mapped)) {
		errno = BIONIC_ENOENT;
		return -1;
	}
	if (stat(mapped, &st) >= 0)
		return 0;
	fix_errno();
	return -1;
}

/* ---- files and folders ---- */

int je_mkdir(const char *path, mode_t mode)
{
	char buf[0x400];
	struct stat st;
	MAP_PATH(mapped, path, buf);

	if (mapped && gone_count != 0)
		gone_forget(mapped);
	int ret = mkdir(mapped, mode);
	if (ret < 0) {
		if (stat(mapped, &st) == 0) {
			errno = BIONIC_EEXIST;
			return -1;
		}
		fix_errno();
	}
	if (fs_logging && log_this(&mkdir_logged, 100))
		log_printf("[fs] mkdir(\"%s\") -> %d", path, ret);
	return ret;
}

int je_rmdir(const char *path)
{
	char buf[0x400];
	MAP_PATH(mapped, path, buf);

	int ret = rmdir(mapped);
	if (ret < 0)
		fix_errno();
	return ret;
}

int je_unlink(const char *path)
{
	char buf[0x400];
	MAP_PATH(mapped, path, buf);

	int ret = unlink(mapped);
	if (ret < 0)
		fix_errno();
	return ret;
}

/* Files and empty folders both. */
int je_remove(const char *path)
{
	char buf[0x400];
	struct stat st;
	MAP_PATH(mapped, path, buf);
	int ret;

	if (stat(mapped, &st) == 0 && (st.st_mode & S_IFMT_MASK) == S_IFDIR_BITS)
		ret = rmdir(mapped);
	else
		ret = unlink(mapped);
	if (ret < 0)
		fix_errno();
	return ret;
}

/* Android's rename replaces the target; the card's does not. */
int je_rename(const char *from, const char *to)
{
	char buf_from[0x400], buf_to[0x400];
	MAP_PATH(old_path, from, buf_from);
	const char *new_path = NULL;
	if (to) {
		new_path = map_path(to, buf_to, sizeof(buf_to));
		if (gone_count != 0)
			gone_forget(new_path);
	}

	int ret = je_replace_file(old_path, new_path);
	if (ret < 0)
		fix_errno();
	log_printf("[fs] rename(\"%s\" -> \"%s\") -> %d", from, to, ret);
	return ret;
}

int je_chdir(const char *path)
{
	char abs[0x200];

	absolute_path(path, abs, sizeof(abs));
	snprintf(cwd, sizeof(cwd), "%s", abs);
	log_printf("[fs] chdir(\"%s\")", cwd);
	return 0;
}

char *je_getcwd(char *buf, size_t size)
{
	if (!buf)
		return strdup(cwd);
	if (size < strlen(cwd) + 1) {
		errno = BIONIC_ERANGE;
		return NULL;
	}
	memcpy(buf, cwd, strlen(cwd) + 1);
	return buf;
}

char *je_realpath(const char *path, char *resolved)
{
	char abs[0x400];
	char buf[0x400];
	struct stat st;

	if (!path) {
		errno = BIONIC_EINVAL;
		return NULL;
	}
	absolute_path(path, abs, sizeof(abs));
	const char *mapped = map_path(abs, buf, sizeof(buf));
	if (stat(mapped, &st) == 0) {
		if (resolved) {
			snprintf(resolved, 0x1000, "%s", abs);
			return resolved;
		}
		return strdup(abs);
	}
	errno = BIONIC_ENOENT;
	if (log_this(&realpath_logged, 50))
		log_printf("[fs] realpath(\"%s\") -> ENOENT", path);
	return NULL;
}

/* ---- directories ---- */

/* bionic's dirent: d_ino, d_off, d_reclen, d_type, d_name[256]. */
typedef struct {
	uint64_t d_ino;
	int64_t d_off;
	uint16_t d_reclen;
	uint8_t d_type;
	char d_name[256];
} bionic_dirent_t;

#define BIONIC_DT_DIR 4
#define BIONIC_DT_REG 8

/* What opendir hands out: the Vita's directory handle, the dirent that
 * readdir returns (it stays valid until the next readdir) and the path. */
typedef struct {
	SceUID handle;
	bionic_dirent_t entry;
	char path[0x200];
} je_dir_t;
_Static_assert(sizeof(je_dir_t) == 800, "directory handle size");

void *je_opendir(const char *path)
{
	char buf[0x400];
	MAP_PATH(mapped, path, buf);

	if (gone_count == 0 || !gone_check(mapped)) {
		je_dir_t *dir = calloc(1, sizeof(*dir));
		dir->handle = sceIoDopen(mapped);
		if (dir->handle >= 0) {
			snprintf(dir->path, sizeof(dir->path), "%s", mapped);
			if (fs_logging && log_this(&opendir_logged, 100))
				log_printf("[fs] opendir(\"%s\") -> ok", path);
			return dir;
		}
		free(dir);
	}
	errno = BIONIC_ENOENT;
	return NULL;
}

bionic_dirent_t *je_readdir(je_dir_t *dir)
{
	SceIoDirent ent;

	if (dir) {
		memset(&ent, 0, sizeof(ent));
		if (sceIoDread(dir->handle, &ent) > 0) {
			memset(&dir->entry, 0, sizeof(dir->entry));
			snprintf(dir->entry.d_name, sizeof(dir->entry.d_name), "%s", ent.d_name);
			dir->entry.d_ino = 1;
			dir->entry.d_reclen = sizeof(bionic_dirent_t);
			dir->entry.d_type = (ent.d_stat.st_mode & S_IFMT_MASK) == SCE_S_IFDIR ?
					    BIONIC_DT_DIR : BIONIC_DT_REG;
			return &dir->entry;
		}
	}
	return NULL;
}

int je_closedir(je_dir_t *dir)
{
	if (!dir)
		return -1;
	sceIoDclose(dir->handle);
	free(dir);
	return 0;
}

/* bionic's struct statfs (ARM EABI), 0x58 bytes. */
typedef struct {
	uint32_t f_type;
	uint32_t f_bsize;
	uint64_t f_blocks;
	uint64_t f_bfree;
	uint64_t f_bavail;
	uint64_t f_files;
	uint64_t f_ffree;
	uint32_t f_fsid[2];
	uint32_t f_namelen;
	uint32_t f_frsize;
	uint32_t f_flags;
	uint32_t f_spare[4];
} bionic_statfs_t;
_Static_assert(sizeof(bionic_statfs_t) == 0x58, "bionic statfs is 0x58 bytes");

/* The card as a FAT volume: 4 KB blocks, the real size and free space. */
int je_statfs(const char *path, bionic_statfs_t *out)
{
	SceIoDevInfo info;
	uint64_t blocks, free_blocks, free_mb;

	memset(out, 0, sizeof(*out));
	if (sceIoDevctl("ux0:", 0x3001, NULL, 0, &info, sizeof(info)) < 0) {
		blocks = 0x800000;
		free_blocks = 0x100000;
		free_mb = 0x1000;
	} else {
		blocks = (uint64_t)info.max_size >> 12;
		free_blocks = (uint64_t)info.free_size >> 12;
		free_mb = (uint64_t)info.free_size >> 20;
	}
	out->f_type = 0x4d44;       /* MSDOS_SUPER_MAGIC */
	out->f_bsize = 0x1000;
	out->f_blocks = blocks;
	out->f_bfree = free_blocks;
	out->f_bavail = free_blocks;
	out->f_files = 0x100000;
	out->f_ffree = 0x80000;
	out->f_namelen = 255;
	out->f_frsize = 0x1000;
	log_printf("[fs] statfs(\"%s\") -> %llu MB free", path ? path : "?", (unsigned long long)free_mb);
	return 0;
}

/* ---- set-up ---- */

void bionic_stdio_init(void)
{
	obb_enabled = plat_mutex_init(&obb_mutex, "je_obb") == 0;
	gone_enabled = plat_mutex_init(&gone_mutex, "je_gone") == 0;
}

/* Turns the "[fs]" lines of successful calls on or off. */
void fs_set_logging(int on)
{
	fs_logging = on;
}

/* How many FILEs are open now. */
int fs_open_files(void)
{
	return open_files;
}

const so_override_t bionic_stdio_overrides[] = {
#include "tables/stdio.inc"
};
const int bionic_stdio_override_count = sizeof(bionic_stdio_overrides) / sizeof(bionic_stdio_overrides[0]);
