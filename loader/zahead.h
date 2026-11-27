#ifndef JE_ZAHEAD_H
#define JE_ZAHEAD_H

#include <stdint.h>
#include <zlib.h>

void zahead_init(void);

int je_inflate(z_streamp strm, int flush);
int je_inflateInit_(z_streamp strm, const char *version, int stream_size);
int je_inflateInit2_(z_streamp strm, int window_bits, const char *version, int stream_size);
int je_inflateReset(z_streamp strm);
int je_inflateEnd(z_streamp strm);
int je_deflate(z_streamp strm, int flush);
int je_deflateInit_(z_streamp strm, int level, const char *version, int stream_size);
int je_deflateInit2_(z_streamp strm, int level, int method, int window_bits, int mem_level,
                     int strategy, const char *version, int stream_size);

/* Appends " | inflate ahead: ..." for the [io] line; returns the length. */
int zahead_report(char *out, int size);

/* 1 when the helper core follows the game's OBB reads (InflateAhead=2), so
 * the OBB layer should note where each read came from (obb_where). */
int zahead_follows_obb(void);

/* From bionic_stdio.c: where data this thread read from an OBB came from,
 * and reads at any OBB offset through the block cache. */
int obb_where(const void *ptr, uint32_t len, int *obb, uint64_t *pos);
int obb_read_at(int obb, uint64_t pos, void *dst, uint32_t len, uint64_t *hint);

#endif
