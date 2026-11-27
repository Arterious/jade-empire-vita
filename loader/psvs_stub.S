@ Weak imports of PSVshellPlus (GrapheneCt) kernel functions a game may call.
@ PSVshellPlus_Kernel exports them as syscalls in the library
@ PSVshellPlus_KernelForUser (version 1). The NIDs are the first four bytes of
@ the SHA-1 of each name, little endian, as its stub library says.
@ Weak (flag 8): without PSVshellPlus the game still starts and these stay
@ unlinked, so clocks.c calls them only after checking that the system linked
@ them (see psvs_linked).

.arch armv7a

.section .vitalink.fstubs.PSVshellPlus_KernelForUser,"ax",%progbits

	.align 4
	.global psvsGetClockFrequency
	.type psvsGetClockFrequency, %function
psvsGetClockFrequency:
	.word 0x00010008
	.word 0x0366B343
	.word 0x3A7A3A18
	.align 4

	.align 4
	.global psvsSetArmClockFrequency
	.type psvsSetArmClockFrequency, %function
psvsSetArmClockFrequency:
	.word 0x00010008
	.word 0x0366B343
	.word 0x698905FF
	.align 4
