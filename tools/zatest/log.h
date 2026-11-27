#ifndef LOG_H
#define LOG_H
#include <stdint.h>
#include <stdio.h>
typedef struct {
	uint64_t inflate_bytes, inflate_us; uint32_t inflate_calls;
	uint32_t obb_waits, deflate_calls; uint64_t deflate_in, deflate_us;
} io_stats_t;
extern io_stats_t g_io;
#define log_printf(...) do { printf(__VA_ARGS__); printf("\n"); } while (0)
#endif
