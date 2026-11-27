@ Direct calls (directcall.c): the trampoline every learning PLT slot of the
@ game library points at. The PLT stub that jumped here left the slot's
@ address in ip (ldr pc, [ip, #n]!) and the caller's return address in lr.
@ Saves the argument registers (and d0 to d7, in case a caller passes values
@ there), asks dc_learn(slot, lr) for the target, and jumps there with every
@ register as the caller left it.
	.syntax unified
	.arm
	.text
	.align 2
	.global dc_trampoline
	.type dc_trampoline, %function
dc_trampoline:
	push	{r0-r3, ip, lr}
	vpush	{d0-d7}
	mov	r0, ip
	mov	r1, lr
	blx	dc_learn
	mov	ip, r0
	vpop	{d0-d7}
	pop	{r0-r3}
	add	sp, sp, #4
	pop	{lr}
	bx	ip
	.size dc_trampoline, .-dc_trampoline
