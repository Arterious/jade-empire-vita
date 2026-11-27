/* Crash reports: registers, symbolized addresses and the stack, then the fatal screen. */
#include <stdio.h>
#include <string.h>
#include <psp2/kernel/modulemgr.h>
#include <kubridge.h>
#include <psp2/kernel/threadmgr.h>

#include "crash.h"
#include "glthread.h"
#include "d3dq.h"
#include "directcall.h"
#include "log.h"
#include "pf.h"
#include "plat.h"
#include "so_util.h"

#define MAX_SYSTEM_MODULES  0x80
#define MAX_STACK_WORDS     256       /* how deep the stack is searched for game code */
#define MAX_STACK_HITS      16
#define MAX_PF_FRAMES       0x28
#define PF_BUFFER_SIZE      0x640

static const char *const fault_names[3] = {
	"data abort", "prefetch abort", "undefined instruction",
};

static SceUID system_modules[MAX_SYSTEM_MODULES];
static SceKernelModuleInfo system_info;
static char pf_buffer[PF_BUFFER_SIZE];

/* Logs an address as "module + offset": one of our libraries, else a
 * system module's segment, else only the number. */
static void crash_symbolize(const char *label, uint32_t addr) {
	so_module_t *m = so_find_by_addr(addr);
	if (m) {
		log_printf("  %-4s 0x%08x  %s + 0x%x", label, addr, m->name, addr - m->base);
		return;
	}

	SceSize count = MAX_SYSTEM_MODULES;
	if (sceKernelGetModuleList(0xff, system_modules, &count) >= 0 && count != 0) {
		for (SceSize i = 0; i < count; i++) {
			memset(&system_info, 0, sizeof(system_info));
			system_info.size = sizeof(system_info);
			if (sceKernelGetModuleInfo(system_modules[i], &system_info) < 0)
				continue;
			for (int seg = 0; seg < 4; seg++) {
				uint32_t vaddr = (uint32_t)system_info.segments[seg].vaddr;
				if (vaddr != 0 && addr >= vaddr && addr < vaddr + system_info.segments[seg].memsz) {
					log_printf("  %-4s 0x%08x  %s seg%d + 0x%x", label, addr, system_info.module_name,
					           seg, addr - vaddr);
					return;
				}
			}
		}
	}
	log_printf("  %-4s 0x%08x", label, addr);
}

static void crash_handler(KuKernelExceptionContext *ctx) {
	static int reporting;
	if (__atomic_exchange_n(&reporting, 1, __ATOMIC_ACQ_REL))
		for (;;) plat_sleep_us(1000000);
	char message[256];

	log_sync_mode();                   /* every line to the card from here on */
	log_printf("==================== CRASH ====================");
	const char *kind = ctx->exceptionType < 3 ? fault_names[ctx->exceptionType] : "unknown";
	log_printf("%s (thread 0x%x)", kind, plat_thread_id());
	crash_symbolize("PC", ctx->pc);
	crash_symbolize("LR", ctx->lr);
	log_printf("  SP 0x%08x  FAR 0x%08x  FSR 0x%08x  CPSR 0x%08x", ctx->sp, ctx->FAR, ctx->FSR, ctx->SPSR);
	log_printf("  r0 %08x r1 %08x r2 %08x r3 %08x", ctx->r0, ctx->r1, ctx->r2, ctx->r3);
	log_printf("  r4 %08x r5 %08x r6 %08x r7 %08x", ctx->r4, ctx->r5, ctx->r6, ctx->r7);
	log_printf("  r8 %08x r9 %08x r10 %08x r11 %08x r12 %08x", ctx->r8, ctx->r9, ctx->r10, ctx->r11, ctx->r12);

	/* Return addresses and function pointers left on the stack show how the
	 * game got here: list the words that point into game code. */
	const uint32_t *stack = (const uint32_t *)ctx->sp;
	int hits = 0;
	SceKernelThreadInfo info = { .size = sizeof(info) };
	unsigned words = 0;
	if (sceKernelGetThreadInfo(plat_thread_id(), &info) >= 0 && info.stackSize > 0) {
		uintptr_t base = (uintptr_t)info.stack;
		uintptr_t offset = (uintptr_t)stack - base;
		if (!(ctx->sp & 3) && offset < (unsigned)info.stackSize)
			words = ((unsigned)info.stackSize - offset) / sizeof(*stack);
	}
	for (unsigned i = 0; i < words && i < MAX_STACK_WORDS; i++) {
		uint32_t word = stack[i];
		so_module_t *m = so_find_by_addr(word);
		if (m && word >= m->text_base && word < m->text_base + m->text_size) {
			log_printf("  stack[%3d] %s + 0x%x", i, m->name, word - m->base);
			if (++hits == MAX_STACK_HITS)
				break;
		}
	}

	if (pf_active()) {
		pf_describe_stack(pf_buffer, PF_BUFFER_SIZE, MAX_PF_FRAMES);
		log_printf("  game thread calls in progress (innermost first): %s", pf_buffer);
	}
	log_printf("  stage: %s; last file: %s", log_stage_name(), log_last_file());
	gt_crash_note();
	dc_crash_note();
	log_printf("================================================");
	log_flush();

	so_module_t *m = so_find_by_addr(ctx->pc);
	if (m)
		snprintf(message, sizeof(message), "The game crashed (%s in %s + 0x%x).", kind, m->name,
		         ctx->pc - m->base);
	else
		snprintf(message, sizeof(message), "The game crashed (%s at 0x%08x).", kind, ctx->pc);
	screen_fatal(message);
}

void crash_init(void) {
	KuKernelExceptionHandlerOpt opt = { sizeof(opt) };
	int r0 = kuKernelRegisterExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_DATA_ABORT, crash_handler, NULL, &opt);
	int r1 = kuKernelRegisterExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_PREFETCH_ABORT, crash_handler, NULL, &opt);
	int r2 = kuKernelRegisterExceptionHandler(KU_KERNEL_EXCEPTION_TYPE_UNDEFINED_INSTRUCTION, crash_handler, NULL, &opt);
	if ((r0 | r1 | r2) < 0) {
		log_printf("[crash] fault handler NOT armed (0x%x 0x%x 0x%x): kubridge is too old for crash reports",
		           r0, r1, r2);
		return;
	}
	log_printf("[crash] fault handler armed");
}
