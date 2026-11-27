#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>
#include <wctype.h>
#include <malloc.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <zlib.h>
#include <psp2/kernel/processmgr.h>

#include "bionic.h"
#include "heap.h"
#include "log.h"
#include "pf.h"
#include "plat.h"
#include "so_util.h"
#include "zahead.h"

/* ---- state ---- */

static char strerror_buf[0x40];
static uint64_t start_time_us;      /* clock() and times() count from bionic_libc_init */
static uint32_t getenv_calls;
static uint32_t mmap_logged;

uint32_t g_heap_allocs;
uint32_t g_heap_frees;

#define CT_U 0x01   /* upper case */
#define CT_L 0x02   /* lower case */
#define CT_N 0x04   /* digit */
#define CT_S 0x08   /* white space */
#define CT_P 0x10   /* punctuation */
#define CT_C 0x20   /* control */
#define CT_X 0x40   /* hex digit */
#define CT_B 0x80   /* the blank (space) */

static unsigned char ctype_table[1 + 256];
static short toupper_table[1 + 256];
static short tolower_table[1 + 256];

uintptr_t je___stack_chk_guard = 0x4a45cafe;
const char *je__ctype_ = (const char *)ctype_table;
const short *je__tolower_tab_ = tolower_table;
const short *je__toupper_tab_ = toupper_table;

void bionic_libc_init(void) {
	for (int c = 0; c < 0x80; c++) {
		unsigned char flags = 0;
		int upper = c >= 'A' && c <= 'Z';
		int lower = c >= 'a' && c <= 'z';
		int digit = c >= '0' && c <= '9';

		if (upper)
			flags = CT_U;
		else if (lower)
			flags = CT_L;
		else if (digit)
			flags = CT_N;
		if (digit || (upper && c <= 'F') || (lower && c <= 'f'))
			flags |= CT_X;
		if (!upper && !lower && !digit) {
			if (c == ' ' || (c >= 9 && c <= 13))
				flags |= CT_S;
			if (c >= 0x21 && c <= 0x7e)
				flags |= CT_P;
			else if (c <= 0x1f || c == 0x7f)
				flags |= CT_C;
			else
				flags |= CT_B;      /* only the space gets here */
		}
		ctype_table[1 + c] = flags;
	}

	toupper_table[0] = -1;
	tolower_table[0] = -1;
	for (int c = 0; c < 0x100; c++) {
		toupper_table[1 + c] = c;
		tolower_table[1 + c] = c;
		if (c >= 'A' && c <= 'Z')
			tolower_table[1 + c] = c + 0x20;
		else if (c >= 'a' && c <= 'z')
			toupper_table[1 + c] = c - 0x20;
	}

	start_time_us = plat_time_us();
}

/* ---- process control ---- */

int je_getpid(void) {
	return 0x1092;
}

int je___cxa_atexit(void) {
	return 0;
}

void je___cxa_finalize(void) {
}

int je_mprotect(void) {
	return 0;
}

int je_umask(void) {
	return 0;
}

void je_exit(int code) {
	log_printf("[libc] exit(%d) called from %p", code, __builtin_return_address(0));
	log_flush();
	sceKernelExitProcess(code);
	__builtin_unreachable();
}

void je_abort(void) {
	void *lr = __builtin_return_address(0);

	log_printf("[libc] abort() called from %p", lr);
	so_module_t *m = so_find_by_addr(lr);
	if (m)
		log_printf("[libc]   = %s + 0x%x", m->name, (unsigned)((uintptr_t)lr - m->base));
	log_fatal("the game called abort()");
}

/* __assert2(file, line, function, expression) */
void je___assert2(const char *file, int line, const char *func, const char *expr) {
	log_fatal("assertion failed: %s (%s:%d %s)", expr, file, line, func);
}

void je___stack_chk_fail(void) {
	log_fatal("stack corruption detected (__stack_chk_fail) near %p", __builtin_return_address(0));
}

int je_system(const char *cmd) {
	log_printf("[libc] system(\"%s\") ignored", cmd ? cmd : "");
	return -1;
}

int je_raise(int sig) {
	log_printf("[libc] raise(%d) ignored", sig);
	return 0;
}

int je_execv(const char *path, char *const argv[]) {
	(void)argv;
	log_printf("[libc] execv(%s) refused", path);
	errno = 0x26;       /* ENOSYS */
	return -1;
}

int je_gethostname(char *name, size_t len) {
	snprintf(name, len, "psvita");
	return 0;
}

/* The game reads errno through __errno(); the numbers stay newlib's. */
int *je___errno(void) {
	return __errno();
}

/* The .ARM.exidx of the module that holds pc, for the C++ unwinder. */
void *je_dl_unwind_find_exidx(void *pc, int *count) {
	return so_find_exidx(pc, count);
}

#define TRACK_MIN 0x4000

void *je_malloc(size_t size) {
	g_heap_allocs++;
	void *p = heap_cache_get(size);
	if (p)
		return p;
	void *caller = pf_caller(__builtin_return_address(0));
	p = malloc(size);
	if (!p && size >= TRACK_MIN)
		p = heap_retry_malloc(size);
	if (!p) {
		if (size != 0) {
			log_printf("[mem] malloc(%u) FAILED (from %p)", (unsigned)size, caller);
			heap_report("malloc failed", 1);
		}
	} else if (size >= TRACK_MIN) {
		memtrack_add(p, size, caller);
	}
	return p;
}

void *je_calloc(size_t count, size_t size) {
	void *caller = pf_caller(__builtin_return_address(0));

	g_heap_allocs++;
	void *p = calloc(count, size);
	if (!p && size && count <= SIZE_MAX / size && count * size >= TRACK_MIN) {
		size_t bytes = count * size;
		p = heap_retry_malloc(bytes);
		if (p)
			memset(p, 0, bytes);
	}
	if (!p) {
		if (count != 0 && size != 0) {
			log_printf("[mem] calloc(%u,%u) FAILED (from %p)", (unsigned)count, (unsigned)size, caller);
			heap_report("calloc failed", 1);
		}
	} else {
		uint64_t total = (uint64_t)count * size;
		if (total >= TRACK_MIN)
			memtrack_add(p, (size_t)total, caller);
	}
	return p;
}

void *je_realloc(void *p, size_t size) {
	void *caller = pf_caller(__builtin_return_address(0));
	void *old_caller = NULL;
	size_t old_size = 0;

	/* A tracked block is taken out of the table before the call; put it
	 * back if the reallocation fails. */
	if (p && malloc_usable_size(p) >= TRACK_MIN)
		old_size = memtrack_take(p, &old_caller);

	g_heap_allocs++;
	void *q = realloc(p, size);
	if (!q) {
		if (size != 0) {
			if (old_size)
				memtrack_add(p, old_size, old_caller);
			log_printf("[mem] realloc(%u) FAILED (from %p)", (unsigned)size, caller);
			heap_report("realloc failed", 1);
		}
	} else if (size >= TRACK_MIN) {
		memtrack_add(q, size, caller);
	}
	return q;
}

void je_free(void *p) {
	if (!p)
		return;
	g_heap_frees++;
	size_t usable = malloc_usable_size(p);
	if (usable >= TRACK_MIN)
		memtrack_remove(p);
	else if (heap_cache_put(p, usable))
		return;
	free(p);
}

void *je_memalign(size_t alignment, size_t size) {
	void *caller = pf_caller(__builtin_return_address(0));

	g_heap_allocs++;
	void *p = memalign(alignment, size);
	if (!p) {
		if (size != 0) {
			log_printf("[mem] memalign(%u, %u) FAILED (from %p)", (unsigned)alignment, (unsigned)size, caller);
			heap_report("memalign failed", 1);
		}
	} else if (size >= TRACK_MIN) {
		memtrack_add(p, size, caller);
	}
	return p;
}

/* The ARM EABI helpers take their arguments in a different order than libc. */
void je___aeabi_memcpy(void *dst, const void *src, size_t n) {
	memcpy(dst, src, n);
}

void je___aeabi_memmove(void *dst, const void *src, size_t n) {
	memmove(dst, src, n);
}

void je___aeabi_memset(void *dst, size_t n, int c) {
	memset(dst, c, n);
}

void je_bcopy(const void *src, void *dst, size_t n) {
	memmove(dst, src, n);
}

#define MMAP_SLOTS 1024
#define MAP_ANONYMOUS_FLAG 0x20     /* bionic's MAP_ANONYMOUS */
#define MREMAP_MAYMOVE_FLAG 1

typedef struct {
	void *base;
	size_t length;
} mmap_slot_t;

static mmap_slot_t mmap_slots[MMAP_SLOTS];
static plat_mutex_t mmap_mutex;
static int mmap_mutex_ready;

static void mmap_lock(void) {
	if (!mmap_mutex_ready)
		mmap_mutex_ready = plat_mutex_init(&mmap_mutex, "je_mmap") == 0;
	plat_mutex_lock(&mmap_mutex);
}

static void mmap_unlock(void) {
	plat_mutex_unlock(&mmap_mutex);
}

void *je_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset) {
	(void)addr; (void)prot;
	void *caller = pf_caller(__builtin_return_address(0));

	void *p = memalign(0x1000, len);
	if (!p) {
		log_printf("[mem] mmap(%u) FAILED: out of memory", (unsigned)len);
		heap_report("mmap failed", 1);
		errno = 0xc;        /* ENOMEM */
		return (void *)-1;
	}
	memtrack_add(p, len, caller);

	if ((flags & MAP_ANONYMOUS_FLAG) || fd < 0) {
		memset(p, 0, len);
	} else {
		off_t saved = lseek(fd, 0, SEEK_CUR);
		lseek(fd, offset, SEEK_SET);
		size_t done = 0;
		while (done < len) {
			ssize_t n = read(fd, (char *)p + done, len - done);
			if (n < 1) {
				memset((char *)p + done, 0, len - done);
				break;
			}
			done += n;
		}
		lseek(fd, saved, SEEK_SET);
	}

	mmap_lock();
	int i;
	for (i = 0; i < MMAP_SLOTS; i++) {
		if (!mmap_slots[i].base) {
			mmap_slots[i].length = len;
			mmap_slots[i].base = p;
			break;
		}
	}
	mmap_unlock();
	if (i == MMAP_SLOTS)
		log_printf("[mem] mmap table full");

	/* the first 20 mappings, then every 1024th */
	uint32_t n = mmap_logged++;
	if (n < 0x14 || (n & 0x3ff) == 0)
		log_printf("[mem] mmap(%u, fd=%d) -> %p", (unsigned)len, fd, p);
	return p;
}

int je_munmap(void *addr, size_t len) {
	(void)len;
	mmap_lock();
	for (int i = 0; i < MMAP_SLOTS; i++) {
		char *base = mmap_slots[i].base;
		if (!base)
			continue;
		if (base == (char *)addr) {
			mmap_slots[i].base = NULL;
			mmap_unlock();
			memtrack_remove(addr);
			free(addr);
			return 0;
		}
		if (base < (char *)addr && (char *)addr < base + mmap_slots[i].length) {
			mmap_slots[i].length = (char *)addr - base;
			mmap_unlock();
			return 0;
		}
	}
	mmap_unlock();
	return 0;
}

void *je_mremap(void *old, size_t old_size, size_t new_size, int flags) {
	if (old_size < new_size) {
		if (!(flags & MREMAP_MAYMOVE_FLAG)) {
			errno = 0xc;    /* ENOMEM */
			return (void *)-1;
		}
		void *p = je_mmap(NULL, new_size, 3, MAP_ANONYMOUS_FLAG, -1, 0);
		if (p != (void *)-1) {
			memcpy(p, old, old_size);
			je_munmap(old, old_size);
		}
		return p;
	}
	/* shrinking keeps the block, only the recorded length changes */
	mmap_lock();
	for (int i = 0; i < MMAP_SLOTS; i++)
		if (mmap_slots[i].base == old)
			mmap_slots[i].length = new_size;
	mmap_unlock();
	return old;
}

/* ---- strings, environment, locale ---- */

char *je_strerror(int err) {
	snprintf(strerror_buf, sizeof(strerror_buf), "error %d", err);
	return strerror_buf;
}

int je_strerror_r(int err, char *buf, size_t len) {
	snprintf(buf, len, "error %d", err);
	return 0;
}

/* The game asks for a lot of variables; log the first 40 and then every 1024th. */
char *je_getenv(const char *name) {
	char *value = getenv(name);
	uint32_t n = getenv_calls++;

	if ((int)n < 0x28 || (n & 0x3ff) == 0)
		log_printf("[libc] getenv(\"%s\") -> %s", name, value ? value : "(null)");
	return value;
}

char *je_setlocale(int category, const char *locale) {
	(void)category; (void)locale;
	return "C";
}

/* fnmatch with the flags of bionic's <fnmatch.h>: FNM_NOESCAPE 1,
 * FNM_PATHNAME 2, FNM_PERIOD 4, FNM_CASEFOLD 0x10. 0 matches, 1 does not. */
#define FNM_NOESCAPE_FLAG 0x01
#define FNM_PATHNAME_FLAG 0x02
#define FNM_PERIOD_FLAG   0x04
#define FNM_CASEFOLD_FLAG 0x10

static int fold_upper(int c) {
	return isupper(c) ? (unsigned char)(c + ' ') : c;
}

int je_fnmatch(const char *pattern, const char *string, int flags) {
	const unsigned char *pat = (const unsigned char *)pattern;
	const unsigned char *s = (const unsigned char *)string;
	const unsigned char *start = s;

	while (*pat) {
		int c = *pat;
		const unsigned char *next = pat + 1;

		if (c == '[') {
			int ch = *s;
			if (ch == 0)
				return 1;
			int first = *next;
			int negate = first == '^' || first == '!';
			if (negate) {
				first = pat[2];
				next = pat + 2;
			}
			if (flags & FNM_CASEFOLD_FLAG)
				ch = fold_upper(ch);
			int matched = 0;
			int cur = first;
			if (cur != 0 && cur != ']') {
				const unsigned char *p = next;
				do {
					int lo = cur;
					int hi;
					if (flags & FNM_CASEFOLD_FLAG)
						lo = fold_upper(lo);
					hi = lo;
					next = p + 1;
					cur = p[1];
					if (cur == '-') {
						hi = p[2];
						if (hi == 0 || hi == ']') {
							/* a trailing '-' is an ordinary character */
							if (ch == lo)
								matched = 1;
							p = next;
							continue;
						}
						next = p + 3;
						if (flags & FNM_CASEFOLD_FLAG)
							hi = fold_upper(hi);
						cur = p[3];
					}
					if (lo <= ch && ch <= hi)
						matched = 1;
					p = next;
				} while (cur != 0 && cur != ']');
			}
			if (cur == ']')
				next++;
			if (negate == matched)
				return 1;
		} else if (c == '*') {
			int after = pat[1];
			while (after == '*') {
				next++;
				after = *next;
			}
			int sc = *s;
			int recurse = 0;

			if (sc == '.') {
				if (flags & FNM_PERIOD_FLAG) {
					if (s == start)
						return 1;
					if (!(flags & FNM_PATHNAME_FLAG)) {
						if (after == 0)
							return 0;
						recurse = 1;
					} else {
						if (s[-1] == '/')
							return 1;
						if (after != 0)
							recurse = 1;
						else
							return strchr((const char *)s, '/') ? 1 : 0;
					}
				} else if (after != 0) {
					recurse = 1;
				}
			} else if (after != 0) {
				if (sc == 0)
					return 1;
				recurse = 1;
			}

			if (!recurse) {
				/* the star ends the pattern */
				if (!(flags & FNM_PATHNAME_FLAG))
					return 0;
				return strchr((const char *)s, '/') ? 1 : 0;
			}
			for (;;) {
				int r = je_fnmatch((const char *)next, (const char *)s, flags & ~FNM_PERIOD_FLAG);
				if (r == 0)
					return 0;
				if (sc == '/' && (flags & FNM_PATHNAME_FLAG))
					return r;
				s++;
				sc = *s;
				if (sc == 0)
					return r;
			}
		} else if (c == '?') {
			int sc = *s;
			if (sc == 0)
				return 1;
			if (sc == '/') {
				if (flags & FNM_PATHNAME_FLAG)
					return 1;
			} else if (sc == '.' && (flags & FNM_PERIOD_FLAG)) {
				if (s == start)
					return 1;
				if ((flags & FNM_PATHNAME_FLAG) && s[-1] == '/')
					return 1;
			}
		} else {
			if (c == '\\' && !(flags & FNM_NOESCAPE_FLAG) && pat[1] != 0) {
				next = pat + 2;
				c = pat[1];
			}
			int sc = *s;
			if (flags & FNM_CASEFOLD_FLAG) {
				c = fold_upper(c);
				sc = fold_upper(sc);
			}
			if (c != sc)
				return 1;
		}
		pat = next;
		s++;
	}
	return *s != 0;
}

/* ---- wide characters (UTF-8 only) ---- */

#define EILSEQ_NEWLIB 0x8a

/* wchar_t is 32 bits in bionic, like in newlib here. A NULL s writes to a
 * scratch buffer, so the length is still returned. */
size_t je_wcrtomb(char *s, uint32_t wc, void *state) {
	unsigned char scratch[4];
	unsigned char *out = s ? (unsigned char *)s : scratch;
	(void)state;

	if (wc < 0x80) {
		out[0] = wc;
		return 1;
	}
	if (wc < 0x800) {
		out[0] = 0xc0 | (wc >> 6);
		out[1] = 0x80 | (wc & 0x3f);
		return 2;
	}
	if (wc < 0x10000) {
		out[0] = 0xe0 | (wc >> 12);
		out[1] = 0x80 | ((wc >> 6) & 0x3f);
		out[2] = 0x80 | (wc & 0x3f);
		return 3;
	}
	if (wc > 0x10ffff) {
		errno = EILSEQ_NEWLIB;
		return (size_t)-1;
	}
	out[0] = 0xf0 | (wc >> 18);
	out[1] = 0x80 | ((wc >> 12) & 0x3f);
	out[2] = 0x80 | ((wc >> 6) & 0x3f);
	out[3] = 0x80 | (wc & 0x3f);
	return 4;
}

size_t je_wcstombs(char *dst, const uint32_t *src, size_t n) {
	size_t count = 0;
	char buf[4];

	while (*src) {
		size_t len = je_wcrtomb(buf, *src, NULL);
		if (len == (size_t)-1)
			return len;
		if (dst) {
			if (n < count + len)
				break;
			memcpy(dst + count, buf, len);
		}
		src++;
		count += len;
	}
	if (dst && count < n)
		dst[count] = 0;
	return count;
}

/* Returns the length of the sequence, 0 for a NUL, (size_t)-2 when n bytes
 * are not enough and (size_t)-1 for bad input. No overlong or surrogate checks. */
size_t je_mbrtowc(uint32_t *pwc, const char *s, size_t n, void *state) {
	const unsigned char *p = (const unsigned char *)s;
	uint32_t wc;
	size_t len;
	(void)state;

	if (!s)
		return 0;
	if (n == 0)
		return (size_t)-2;

	wc = p[0];
	if (wc & 0x80) {
		if ((wc & 0xe0) == 0xc0) {
			wc &= 0x1f;
			len = 2;
		} else if ((wc & 0xf0) == 0xe0) {
			wc &= 0x0f;
			len = 3;
		} else if ((wc & 0xf8) == 0xf0) {
			wc &= 0x07;
			len = 4;
		} else {
			errno = EILSEQ_NEWLIB;
			return (size_t)-1;
		}
		if (n < len)
			return (size_t)-2;
		for (size_t i = 1; i < len; i++) {
			unsigned char b = p[i];
			wc = (b & 0x3f) | (wc << 6);
			if ((b & 0xc0) != 0x80) {
				errno = EILSEQ_NEWLIB;
				return (size_t)-1;
			}
		}
	} else {
		len = 1;
	}
	if (pwc)
		*pwc = wc;
	return wc ? len : 0;
}

size_t je_mbstowcs(uint32_t *dst, const char *src, size_t n) {
	size_t count = 0;

	if (*src) {
		do {
			uint32_t wc;
			if (dst && count >= n)
				return count;
			size_t len = je_mbrtowc(&wc, src, 4, NULL);
			src += len;
			if (len >= (size_t)-2)
				return (size_t)-1;
			if (dst)
				dst[count] = wc;
			count++;
		} while (*src);
	}
	if (dst && count < n)
		dst[count] = 0;
	return count;
}

typedef struct {
	int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
	long tm_gmtoff;
	const char *tm_zone;
} bionic_tm_t;

_Static_assert(sizeof(bionic_tm_t) == 0x2c, "bionic struct tm");
_Static_assert(sizeof(time_t) == 4, "time_t is 32 bits");
_Static_assert(sizeof(struct tm) == 0x24, "newlib struct tm");
_Static_assert(sizeof(off_t) == 4, "off_t is 32 bits");

static void tm_to_bionic(bionic_tm_t *out, const struct tm *in) {
	memcpy(out, in, sizeof(*in));
	out->tm_gmtoff = 0;
	out->tm_zone = "UTC";
}

static bionic_tm_t static_tm;       /* what localtime and gmtime return */

bionic_tm_t *je_localtime_r(const time_t *t, bionic_tm_t *out) {
	time_t seconds = *t;
	struct tm tmp;

	if (!localtime_r(&seconds, &tmp))
		return NULL;
	tm_to_bionic(out, &tmp);
	return out;
}

bionic_tm_t *je_gmtime_r(const time_t *t, bionic_tm_t *out) {
	time_t seconds = *t;
	struct tm tmp;

	if (!gmtime_r(&seconds, &tmp))
		return NULL;
	tm_to_bionic(out, &tmp);
	return out;
}

bionic_tm_t *je_localtime(const time_t *t) {
	time_t seconds = *t;
	struct tm tmp;

	if (!localtime_r(&seconds, &tmp))
		return NULL;
	tm_to_bionic(&static_tm, &tmp);
	return &static_tm;
}

bionic_tm_t *je_gmtime(const time_t *t) {
	time_t seconds = *t;
	struct tm tmp;

	if (!gmtime_r(&seconds, &tmp))
		return NULL;
	tm_to_bionic(&static_tm, &tmp);
	return &static_tm;
}

time_t je_mktime(bionic_tm_t *t) {
	struct tm tmp;

	memcpy(&tmp, t, sizeof(tmp));
	time_t r = mktime(&tmp);
	memcpy(t, &tmp, sizeof(tmp));
	return r;
}

char *je_ctime(const time_t *t) {
	time_t seconds = *t;
	return ctime(&seconds);
}

char *je_asctime(const bionic_tm_t *t) {
	struct tm tmp;

	memcpy(&tmp, t, sizeof(tmp));
	return asctime(&tmp);
}

size_t je_strftime(char *buf, size_t max, const char *fmt, const bionic_tm_t *t) {
	struct tm tmp;

	memcpy(&tmp, t, sizeof(tmp));
	return strftime(buf, max, fmt, &tmp);
}

int je_gettimeofday(struct timeval *tv, void *tz) {
	(void)tz;
	return gettimeofday(tv, NULL);
}

time_t je_time(time_t *out) {
	struct timeval tv;

	gettimeofday(&tv, NULL);
	if (out)
		*out = tv.tv_sec;
	return tv.tv_sec;
}

/* CLOCK_REALTIME (0) is the wall clock, every other clock is the time since
 * the process started. */
int je_clock_gettime(int clock_id, struct timespec *ts) {
	if (clock_id == 0) {
		struct timeval tv;

		gettimeofday(&tv, NULL);
		ts->tv_sec = tv.tv_sec;
		ts->tv_nsec = tv.tv_usec * 1000;
		return 0;
	}
	uint64_t us = plat_time_us();

	ts->tv_sec = (uint32_t)(us / 1000000);
	ts->tv_nsec = (uint32_t)(us % 1000000) * 1000;
	return 0;
}

/* bionic's clock_t is in microseconds since start (CLOCKS_PER_SEC 1000000);
 * times() counts hundredths of a second. */
long je_clock(void) {
	return (long)(plat_time_us() - start_time_us);
}

typedef struct {
	long tms_utime, tms_stime, tms_cutime, tms_cstime;
} bionic_tms_t;

long je_times(bionic_tms_t *buf) {
	long ticks = (long)((plat_time_us() - start_time_us) / 10000);

	if (buf) {
		buf->tms_utime = ticks;
		buf->tms_stime = 0;
		buf->tms_cutime = 0;
		buf->tms_cstime = 0;
	}
	return ticks;
}

int je_usleep(uint32_t us) {
	plat_sleep_us(us);
	return 0;
}

int je_nanosleep(const struct timespec *req, struct timespec *rem) {
	if (rem) {
		rem->tv_sec = 0;
		rem->tv_nsec = 0;
	}
	int64_t us = (int64_t)req->tv_sec * 1000000 + req->tv_nsec / 1000;
	plat_sleep_us((uint32_t)(us >> 32) ? 0xffffffffu : (uint32_t)us);
	return 0;
}

/* select() is only used by the game to sleep. */
int je_select(int nfds, void *r, void *w, void *e, struct timeval *timeout) {
	(void)nfds; (void)r; (void)w; (void)e;
	if (timeout)
		plat_sleep_us(timeout->tv_sec * 1000000 + timeout->tv_usec);
	return 0;
}

/* ---- system information ---- */

/* bionic's _SC_ numbers. */
#define SC_CLK_TCK          6
#define SC_OPEN_MAX         7
#define SC_PAGESIZE         0x27
#define SC_PAGE_SIZE        0x28
#define SC_NPROCESSORS_CONF 0x60
#define SC_NPROCESSORS_ONLN 0x61
#define SC_PHYS_PAGES       0x62
#define SC_AVPHYS_PAGES     0x63

long je_sysconf(int name) {
	switch (name) {
	case SC_CLK_TCK:
		return 100;
	case SC_OPEN_MAX:
		return 0x100;
	case SC_PAGESIZE:
	case SC_PAGE_SIZE:
		return 0x1000;
	case SC_NPROCESSORS_CONF:
	case SC_NPROCESSORS_ONLN:
		return 3;
	case SC_PHYS_PAGES:
		return 0x20000;     /* 512 MB */
	case SC_AVPHYS_PAGES:
		return 0x8000;      /* 128 MB */
	}
	log_printf("[libc] sysconf(%d) unknown -> -1", name);
	errno = 0x16;       /* EINVAL */
	return -1;
}

/* bionic's struct sysinfo (64 bytes). */
typedef struct {
	long uptime;
	unsigned long loads[3];
	unsigned long totalram, freeram, sharedram, bufferram;
	unsigned long totalswap, freeswap;
	unsigned short procs;
	unsigned short pad;
	unsigned long totalhigh, freehigh;
	unsigned int mem_unit;
	char reserved[8];
} bionic_sysinfo_t;

_Static_assert(sizeof(bionic_sysinfo_t) == 0x40, "bionic struct sysinfo");

int je_sysinfo(bionic_sysinfo_t *info) {
	memset(info, 0, sizeof(*info));
	info->uptime = (long)(plat_time_us() / 1000000);
	info->totalram = 0x20000000;
	info->freeram = 0x10000000;
	info->procs = 1;
	info->mem_unit = 1;
	return 0;
}

/* No limits: both values are 0x7fffffff (a 32 bit rlimit). */
int je_getrlimit(int resource, uint32_t limit[2]) {
	(void)resource;
	limit[0] = 0x7fffffff;
	limit[1] = 0x7fffffff;
	return 0;
}

int je_setrlimit(void) {
	return 0;
}

int je_ioctl(void) {
	errno = 0x19;       /* ENOTTY */
	return -1;
}

int je_inotify_init(void) {
	errno = 0x26;       /* ENOSYS */
	return -1;
}

int je_inotify_add_watch(void) {
	errno = 0x26;       /* ENOSYS */
	return -1;
}

int je_inotify_rm_watch(void) {
	return 0;
}

#define BIONIC_FP_INFINITE  1
#define BIONIC_FP_NAN       2
#define BIONIC_FP_NORMAL    4
#define BIONIC_FP_SUBNORMAL 8
#define BIONIC_FP_ZERO      0x10

int je___fpclassifyd(double x) {
	double a = fabs(x);

	if (a != a)
		return BIONIC_FP_NAN;
	if (a > DBL_MAX)
		return BIONIC_FP_INFINITE;
	if (a >= DBL_MIN)
		return BIONIC_FP_NORMAL;
	return x == 0.0 ? BIONIC_FP_ZERO : BIONIC_FP_SUBNORMAL;
}

int je___fpclassifyf(float x) {
	double a = fabs((double)x);

	if (a != a)
		return BIONIC_FP_NAN;
	if (a > DBL_MAX)
		return BIONIC_FP_INFINITE;
	if (a >= DBL_MIN)
		return BIONIC_FP_NORMAL;
	return x == 0.0f ? BIONIC_FP_ZERO : BIONIC_FP_SUBNORMAL;
}

int je___isfinite(double x) {
	return fabs(x) <= DBL_MAX;
}

int je___isfinitef(float x) {
	return fabsf(x) <= FLT_MAX;
}

int je___isnan(double x) {
	return x != x;
}

int je___isinf(double x) {
	double a = fabs(x);

	if (!(a > DBL_MAX))
		return 0;
	return signbit(x) ? -1 : 1;
}

int je___signbit(double x) {
	uint64_t bits;

	memcpy(&bits, &x, sizeof(bits));
	return (int)(bits >> 63);
}

int je___signbitf(float x) {
	uint32_t bits;

	memcpy(&bits, &x, sizeof(bits));
	return (int)(bits >> 31);
}

/* long double is a double in bionic's ARM ABI. */
double je_scalbnl(double x, int n) {
	return scalbn(x, n);
}

/* ---- zlib: zahead.c (inflate in big pieces and ahead, the saves' level) ---- */

/* ---- Android log ---- */

static const char *const log_priority[9] = { "?", "?", "V", "D", "I", "W", "E", "F", "S" };

int je___android_log_print(unsigned prio, const char *tag, const char *fmt, ...) {
	char text[0x401];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(text, 0x400, fmt, ap);
	va_end(ap);

	size_t len = strlen(text);
	while (len != 0 && (text[len - 1] == '\r' || text[len - 1] == '\n'))
		text[--len] = 0;

	log_printf("[%s/%s] %s", prio < 9 ? log_priority[prio] : "?", tag ? tag : "", text);
	return 1;
}

int je___android_log_vprint(unsigned prio, const char *tag, const char *fmt, va_list ap) {
	char text[0x400];

	vsnprintf(text, sizeof(text), fmt, ap);
	je___android_log_print(prio, tag, "%s", text);
	return 1;
}

int je___android_log_write(unsigned prio, const char *tag, const char *text) {
	je___android_log_print(prio, tag, "%s", text ? text : "");
	return 1;
}

/* ---- the table ---- */

const so_override_t bionic_libc_overrides[] = {
#include "tables/libc.inc"
};
const int bionic_libc_override_count = sizeof(bionic_libc_overrides) / sizeof(bionic_libc_overrides[0]);
