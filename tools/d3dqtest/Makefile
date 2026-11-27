# d3dqtest: loader/d3dq_stubs.S in an ARM emulator (Python unicorn:
# pip install unicorn). make, then python3 run.py
V ?= $(VITASDK)/bin
all: test.elf

test.elf: harness.c ../../loader/d3dq_stubs.S link.ld
	$(V)/arm-vita-eabi-gcc -O1 -mthumb -mcpu=cortex-a9 -mfloat-abi=hard -ffreestanding -nostdlib -c harness.c -o harness.o
	$(V)/arm-vita-eabi-gcc -c ../../loader/d3dq_stubs.S -o stubs.o
	$(V)/arm-vita-eabi-ld -T link.ld harness.o stubs.o -o test.elf

clean:
	rm -f *.o test.elf
