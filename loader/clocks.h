#ifndef JE_CLOCKS_H
#define JE_CLOCKS_H

unsigned clock_measure_mhz(void);

/* The clocks at start-up. The loader raises them only when no overclocking
 * plugin has raised them or is set up to: it never undoes a plugin's clocks. */
void clocks_setup(void);

/* Called once a second by the watchdog: times the CPU every 10 seconds and
 * logs changes (with what PSVshellPlus says it runs). It never sets a clock. */
void clocks_watch(void);

/* The last timed CPU clock in MHz (0 before the first). */
unsigned clocks_last_mhz(void);

#endif
