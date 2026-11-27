#ifndef JE_REPLACE_H
#define JE_REPLACE_H

/* Move a complete source file into place. Returns the usual rename result. */
int je_replace_file(const char *from, const char *to);
/* Recover an interrupted fallback replacement before opening a known file. */
int je_recover_file(const char *path);
void je_recover_saves(const char *dir, int scan_slots);
#endif
