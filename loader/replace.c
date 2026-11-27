#include <errno.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "replace.h"
#include "log.h"

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
extern int __vita_sce_errno_to_errno(int code, int dummy);
/* Vita newlib rename removes its destination before checking its source. */
static int move_file(const char *from, const char *to) {
	int error = sceIoRename(from, to);
	if (error >= 0)
		return 0;
	errno = __vita_sce_errno_to_errno(error, 0);
	return -1;
}
/* Log rotation also runs on a native Vita thread before game startup. */
static unsigned replacing;
static void lock_replace(void) {
	while (__atomic_exchange_n(&replacing, 1, __ATOMIC_ACQUIRE))
		sceKernelDelayThread(1000);
}
static void unlock_replace(void) {
	__atomic_store_n(&replacing, 0, __ATOMIC_RELEASE);
}
#else
#include <pthread.h>
#define move_file rename
static pthread_mutex_t replacement_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_replace(void) { pthread_mutex_lock(&replacement_lock); }
static void unlock_replace(void) { pthread_mutex_unlock(&replacement_lock); }
#endif

static int backup_name(const char *path, char *backup, size_t size) {
	if (snprintf(backup, size, "%s.je-rollback", path) >= (int)size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int recover_locked(const char *to, const char *backup) {
	struct stat st;
	if (stat(backup, &st) < 0)
		return errno == ENOENT ? 0 : -1;
	if (!S_ISREG(st.st_mode)) {
		errno = EEXIST;
		return -1;
	}
	if (stat(to, &st) < 0)
		return errno == ENOENT ? move_file(backup, to) : -1;
	if (!S_ISREG(st.st_mode)) {
		errno = EEXIST;
		return -1;
	}
	return unlink(backup);
}

int je_recover_file(const char *path) {
	char backup[1100];
	if (backup_name(path, backup, sizeof(backup)) < 0)
		return -1;
	lock_replace();
	int rc = recover_locked(path, backup);
	unlock_replace();
	return rc;
}

int je_replace_file(const char *from, const char *to) {
	char backup[1100];
	struct stat src, dst;
	if (!from || !to) {
		errno = EFAULT;
		return -1;
	}
	if (backup_name(to, backup, sizeof(backup)) < 0)
		return -1;
	lock_replace();
	int rc = move_file(from, to);
	if (rc == 0 || errno != EEXIST)
		goto done;
	if (stat(from, &src) < 0 || stat(to, &dst) < 0)
		goto done;
	if (!S_ISREG(src.st_mode) || !S_ISREG(dst.st_mode)) {
		errno = EEXIST;
		goto done;
	}
	if (strcasecmp(from, to) == 0) {
		rc = 0;
		goto done;
	}
	if (strcasecmp(from, backup) == 0 || stat(backup, &dst) == 0) {
		errno = EEXIST;
		goto done;
	}
	if (errno != ENOENT || move_file(to, backup) < 0)
		goto done;
	rc = move_file(from, to);
	if (rc == 0) {
		unlink(backup);
	} else {
		int failure = errno;
		if (move_file(backup, to) == 0)
			errno = failure;
	}
done:
	{
		int failure = errno;
		unlock_replace();
		errno = failure;
	}
	return rc;
}

/* Saves live directly in the saves directory or one level below, in a slot.
 * Only names reserved for interrupted replacements are opened for recovery. */

void je_recover_saves(const char *dir, int scan_slots) {
	DIR *d = opendir(dir);
	if (!d)
		return;
	const char suffix[] = ".je-rollback";
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		const char *name = ent->d_name;
		if (!strcmp(name, ".") || !strcmp(name, ".."))
			continue;
		char path[1100];
		int len = snprintf(path, sizeof(path), "%s/%s", dir, name);
		if (len < 0 || len >= (int)sizeof(path))
			continue;
		size_t n = strlen(name);
		if (n > sizeof(suffix)-1 && !strcmp(name + n - (sizeof(suffix)-1), suffix)) {
			path[len - (sizeof(suffix)-1)] = 0;
			if (je_recover_file(path) < 0)
				log_printf("[fs] interrupted replacement needs recovery: %s", path);
		} else if (scan_slots) {
			struct stat st;
			if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
				je_recover_saves(path, 0);
		}
	}
	closedir(d);
}
