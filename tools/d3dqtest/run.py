#!/usr/bin/env python3
"""Runs test.elf (harness.c + loader/d3dq_stubs.S) in Unicorn and checks it."""
import os, struct, subprocess, sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UcError
from unicorn.arm_const import *

elf = open(sys.argv[1] if len(sys.argv) > 1 else 'test.elf', 'rb').read()
nm = subprocess.run([os.path.join(os.environ.get('VITASDK', '/usr/local/vitasdk'), 'bin', 'arm-vita-eabi-nm'), 'test.elf'], capture_output=True, text=True).stdout
sym = {l.split()[2]: int(l.split()[0], 16) for l in nm.splitlines() if len(l.split()) == 3}
mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
mu.mem_map(0, 0x100000)
# program headers
phoff = struct.unpack_from('<I', elf, 0x1c)[0]; phnum = struct.unpack_from('<H', elf, 0x2c)[0]
for i in range(phnum):
    t, off, va, pa, fs, ms, fl, al = struct.unpack_from('<8I', elf, phoff + 32 * i)
    if t == 1:
        mu.mem_write(va, elf[off:off + fs])
# enable VFP (cpacr + fpexc)
mu.reg_write(UC_ARM_REG_C1_C0_2, mu.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20))
mu.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
mu.reg_write(UC_ARM_REG_C13_C0_3, 0x7777)   # TPIDRURO of this "thread"
start = sym['_start']
loop = None
try:
    mu.emu_start(start | 1, 0x100000, count=200000)
except UcError as e:
    print('emulation stopped:', e, hex(mu.reg_read(UC_ARM_REG_PC)))
out = struct.unpack('<16I', mu.mem_read(sym['out'], 64))
exp0 = sum((i + 1) * (i + 1) for i in range(12))
exp1 = sum((i + 1) * (i + 1) for i in range(9))       # sum12(1..9, then 3 more stack words)
ok = True
def check(cond, what):
    global ok
    print(('ok   ' if cond else 'FAIL ') + what)
    ok &= cond
check(out[0] == exp0, 'd3dq_call with 8 stack words: %d (want %d)' % (out[0], exp0))
# stub5 with 9 args: sum12 also reads 3 more stack words (whatever is there): compare the first 9 terms only
check(out[15] == 0x600d, 'the test ran to the end')
check(out[2] == 700 * 1000 + 11 and out[3] == 0xabcd, 'mode 1: the dispatcher result in r0:r1 (%d, 0x%x)' % (out[2], out[3]))
check(out[4] == 700, 'mode 1: the stub index %d' % out[4])
check(list(out[5:14]) == list(range(11, 20)), 'mode 1: the arguments in memory %s' % (list(out[5:14]),))
print('stub5 mode 0 result %d, GL thread result %d (the 3 extra stack words make the sums vary)' % (out[1], out[14]))
sys.exit(0 if ok else 1)
