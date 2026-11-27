/* Emulator test of d3dq_stubs.S (tools/d3dqtest/run.py runs it in Unicorn).
 * Built for ARM without a C library; the results go to `out`. */
#include <stdint.h>

uintptr_t d3dq_gl_tp;
volatile uint32_t d3dq_mode;
void *d3dq_orig[1024];
extern char d3dq_stubs[];
uint64_t d3dq_call(void *fn, const uint32_t *args, uint32_t nstack);

volatile uint32_t out[64];
static uint32_t seen_idx, seen_args[12];

/* what the C side gets: the stub index and the arguments in memory */
uint64_t d3dq_dispatch(uint32_t idx, uint32_t *args) {
	seen_idx = idx;
	for (int i = 0; i < 12; i++)
		seen_args[i] = args[i];
	return ((uint64_t)0xabcd << 32) | (idx * 1000 + args[0]);
}

/* a game function with 12 arguments, 8 on the stack */
uint32_t sum12(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g, uint32_t h,
               uint32_t i, uint32_t j, uint32_t k, uint32_t l) {
	return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i + 10 * j + 11 * k + 12 * l;
}

typedef uint64_t (*fn9_t)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

void test_main(void) {
	/* 1: d3dq_call with stack arguments */
	static const uint32_t a[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
	out[0] = (uint32_t)d3dq_call((void *)sum12, a, 8);
	/* 2: a stub while the mode is 0: straight to the original */
	d3dq_orig[5] = (void *)sum12;
	d3dq_mode = 0;
	d3dq_gl_tp = 0x5555;
	fn9_t stub5 = (fn9_t)(void *)(d3dq_stubs + 8 * 5);
	out[1] = (uint32_t)stub5(1, 2, 3, 4, 5, 6, 7, 8, 9);
	/* 3: mode 1, another thread: to the dispatcher */
	d3dq_mode = 1;
	fn9_t stub700 = (fn9_t)(void *)(d3dq_stubs + 8 * 700);
	uint64_t r = stub700(11, 12, 13, 14, 15, 16, 17, 18, 19);
	out[2] = (uint32_t)r;
	out[3] = (uint32_t)(r >> 32);
	out[4] = seen_idx;
	for (int i = 0; i < 9; i++)
		out[5 + i] = seen_args[i];
	/* 4: mode 1 on the GL thread: straight to the original */
	uint32_t tp;
	__asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
	d3dq_gl_tp = tp;
	out[14] = (uint32_t)stub5(1, 1, 1, 1, 1, 1, 1, 1, 1);
	out[15] = 0x600d;
}

__attribute__((naked, section(".text.start"))) void _start(void) {
	__asm__ volatile("ldr sp, =0x80000\n bl test_main\n 1: b 1b\n");
}
