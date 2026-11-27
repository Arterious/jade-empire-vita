#ifndef JE_APK_H
#define JE_APK_H

/* All four game libraries are in ux0:data/jadeempire. */
int apk_libs_present(void);

/* Looks for a *.apk file in ux0:data/jadeempire and writes its path to `out`.
 * 1 when one was found. */
int apk_find(char *out, int size);

int apk_extract(const char *apk_path, int need_main, int need_patch);

#endif
