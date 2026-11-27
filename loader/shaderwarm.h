#ifndef JE_SHADERWARM_H
#define JE_SHADERWARM_H

void shaderwarm_init(void);

/* " (warm: N from memory, M from the card, K new)" for the [perf] line. */
int shaderwarm_report(char *out, int size);

#endif
