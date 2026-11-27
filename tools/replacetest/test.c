/* gcc -I../../loader test.c ../../loader/replace.c -pthread -Wl,--wrap=rename -o test
 * Run in an empty temporary directory. The wrapper models Vita's EEXIST. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "replace.h"
static int fail_commit;
int __real_rename(const char *, const char *);
int __wrap_rename(const char *src, const char *dst) {
	if (access(src, F_OK)) return -1;
	if (!access(dst, F_OK)) { errno = EEXIST; return -1; }
	if (fail_commit && !strcmp(src, "incoming")) { errno = EIO; return -1; }
	return __real_rename(src, dst);
}
void log_printf(const char *fmt, ...) { (void)fmt; }
static void put(const char *path, int byte) {
	FILE *f = fopen(path,"wb"); assert(f); assert(fputc(byte,f) == byte); assert(!fclose(f));
}
static int get(const char *path) {
	FILE *f = fopen(path,"rb"); assert(f); int byte = fgetc(f); fclose(f); return byte;
}
int main(void) {
	put("slot",1);
	assert(je_replace_file("missing","slot") < 0 && get("slot")==1);
	put("incoming",2); fail_commit=1;
	assert(je_replace_file("incoming","slot") < 0 && get("slot")==1 && get("incoming")==2);
	fail_commit=0;
	assert(!je_replace_file("incoming","slot") && get("slot")==2);
	assert(!__real_rename("slot","slot.je-rollback"));
	je_recover_saves(".",1); assert(get("slot")==2);
	put("slot.je-rollback",1);
	je_recover_saves(".",1); assert(get("slot")==2 && access("slot.je-rollback",F_OK));
	assert(!mkdir("folder",0700));
	put("folder/save.je-rollback",3);
	je_recover_saves(".",1); assert(get("folder/save")==3);
	puts("save replacement, failed commit, interrupted commit and slot recovery passed");
}
