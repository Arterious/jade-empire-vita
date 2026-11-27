@ D3D on the GL thread (d3dq.c): the entry points every hooked Direct3D
@ function goes through, and the call helper the GL thread runs them with.
@
@ Stub i (8 bytes, ARM) puts i in ip and jumps to d3dq_entry. Vtable entries
@ and GOT slots of the hooked functions point at the stubs; a PLT stub that
@ jumped here left its slot in ip, which the stub overwrites.
@
@ d3dq_entry: on the GL thread, or while d3dq_mode is 0, it jumps to
@ d3dq_orig[i] with every register as the caller left it. Anywhere else it
@ pushes r0 to r3 below the caller's stack arguments, so that the arguments
@ lie in memory one after the other (r0 to r3, then the stack words), and
@ calls d3dq_dispatch(i, args), whose 64-bit result goes back in r0 and r1.
@ The game library uses the softfp calling convention: every argument and
@ result, floats too, is in core registers or on the stack.
	.syntax unified
	.arm
	.text

	.align 3
	.global d3dq_stubs
	.type d3dq_stubs, %function
d3dq_stubs:
	.set i, 0
	.rept 1024
	movw	ip, #i
	b	d3dq_entry
	.set i, i + 1
	.endr
	.size d3dq_stubs, .-d3dq_stubs

	.align 2
	.global d3dq_entry
	.type d3dq_entry, %function
d3dq_entry:
	push	{r0, r1}
	mrc	p15, 0, r0, c13, c0, 3
	ldr	r1, .Lgl_tp
	ldr	r1, [r1]
	cmp	r0, r1
	beq	1f
	ldr	r1, .Lmode
	ldr	r1, [r1]
	cmp	r1, #0
	bne	2f
1:	ldr	r0, .Lorig
	ldr	ip, [r0, ip, lsl #2]
	pop	{r0, r1}
	bx	ip
2:	pop	{r0, r1}
	push	{r0-r3}
	push	{r4, lr}
	mov	r0, ip
	add	r1, sp, #8
	bl	d3dq_dispatch
	pop	{r4, lr}
	add	sp, sp, #16
	bx	lr
	.align 2
.Lgl_tp:
	.word	d3dq_gl_tp
.Lmode:
	.word	d3dq_mode
.Lorig:
	.word	d3dq_orig
	.size d3dq_entry, .-d3dq_entry

@ uint64_t d3dq_call(void *fn, const uint32_t *args, uint32_t nstack):
@ fn(args[0], args[1], args[2], args[3], then args[4] to args[4 + nstack - 1]
@ on the stack). args always has at least four words.
	.align 2
	.global d3dq_call
	.type d3dq_call, %function
d3dq_call:
	push	{r4, r5, r6, lr}
	mov	r4, r0
	mov	r5, r1
	lsl	r6, r2, #2
	add	r6, r6, #7
	bic	r6, r6, #7
	sub	sp, sp, r6
	add	r1, r5, #16
	mov	r0, #0
1:	cmp	r0, r2
	bhs	2f
	ldr	r3, [r1, r0, lsl #2]
	str	r3, [sp, r0, lsl #2]
	add	r0, r0, #1
	b	1b
2:	ldm	r5, {r0-r3}
	blx	r4
	add	sp, sp, r6
	pop	{r4, r5, r6, pc}
	.size d3dq_call, .-d3dq_call
