#ifndef JE_MAIN_H
#define JE_MAIN_H

#include "so_util.h"

extern so_module_t g_core;    /* libJadeEmpireCore.so */

void main_call_java(const char *name);
void main_quit_async(void);
void main_fatal_data(void) __attribute__((noreturn));

#endif
