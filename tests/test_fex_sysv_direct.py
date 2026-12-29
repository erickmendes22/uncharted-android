"""Execute both AArch64 adapters against the same SysV frames (keystone, unicorn)."""
from pathlib import Path
from random import Random
from struct import pack
import keystone as ks
import unicorn as uc
import unicorn.arm64_const as reg

source = (Path(__file__).resolve().parents[1]/"src/guest_cpu_fex.cpp").read_text()
assembler = ks.Ks(ks.KS_ARCH_ARM64, ks.KS_MODE_LITTLE_ENDIAN)
rng = Random(0xE1DE)
machine = uc.Uc(uc.UC_ARCH_ARM64, uc.UC_MODE_ARM)
machine.mem_map(0x10000, 0x30000)
target, stop, top = 0x14000, 0x15000, 0x40000
def install(name, addr):
    asm = source.split("\n"+name+":\n")[1].split(".size")[0]
    data = bytes(assembler.asm(asm, addr)[0])
    machine.mem_write(addr, data)
    return len(data)//4
print("ARM64 instructions (adapter only)", install("bb_call_host",0x10000),
      install("bb_call_sysv_direct",0x11000))
print("short",install("bb_call_sysv_regs",0x12000))
def words(n):
    return [rng.getrandbits(64) for _ in range(n)]
def encode(values):
    return pack("<"+"Q"*len(values), *values)
def put(at, values):
    machine.mem_write(at,encode(values))
def read(base,n):
    return [machine.reg_read(base+i) for i in range(n)]
def write(base, values):
    for i,v in enumerate(values):
        machine.reg_write(base+i,v)
for iteration in range(4096):
    g, xmm, stk, result, saved = words(16), words(16), words(10), words(4), words(10)
    g[4] = 0x20000 + iteration%16
    args = [g[i] for i in [7,6,2,10,8,9]]+stk[:2]
    put(g[4]+8,stk)
    put(0x21000,g)
    put(0x22000,xmm)
    put(0x23000,args)
    put(0x24000,xmm[::2])
    put(0x25000,stk[2:])
    for pc,inp in [(0x10000,[target,0x23000,0x24000,0x26000,0x25000]),
                   (0x11000,[target,0x21000,0x22000,0x26000]),(0x12000,[target,0x21000,0x22000,0x26000])]:
        put(0x26000,words(4))
        write(reg.UC_ARM64_REG_X0, inp)
        write(reg.UC_ARM64_REG_X19,saved)
        machine.reg_write(reg.UC_ARM64_REG_X29,17)
        machine.reg_write(reg.UC_ARM64_REG_LR,stop)
        machine.reg_write(reg.UC_ARM64_REG_SP,top)
        machine.emu_start(pc,target,count=64)
        assert machine.reg_read(reg.UC_ARM64_REG_PC)==target
        if pc==0x12000:
            assert read(reg.UC_ARM64_REG_X0,6)==args[:6]
            assert read(reg.UC_ARM64_REG_D0,2)==xmm[::2][:2]
            assert machine.reg_read(reg.UC_ARM64_REG_SP)==top-32
        else:
            assert read(reg.UC_ARM64_REG_X0,8)==args
        if pc!=0x12000: assert read(reg.UC_ARM64_REG_D0,8)==xmm[::2]
        sp = machine.reg_read(reg.UC_ARM64_REG_SP)
        if pc!=0x12000: assert sp%16==0 and machine.mem_read(sp,64)==encode(stk[2:])
        write(reg.UC_ARM64_REG_X0,result[:2]+words(16))
        write(reg.UC_ARM64_REG_D0,result[2:])
        machine.emu_start(machine.reg_read(reg.UC_ARM64_REG_LR),stop,count=16)
        assert machine.mem_read(0x26000,32)==encode(result)
        assert machine.reg_read(reg.UC_ARM64_REG_SP)==top
        assert machine.reg_read(reg.UC_ARM64_REG_X29)==17
        assert read(reg.UC_ARM64_REG_X19,10)==saved
print("4096 triplet frames OK")
# The fixed-arity path must work even with no readable guest stack.
g[4] = 0x80000
put(0x21000,g)
write(reg.UC_ARM64_REG_X0,[target,0x21000,0x22000,0x26000])
machine.emu_start(0x12000,target,count=64)
assert machine.reg_read(reg.UC_ARM64_REG_PC)==target
assert read(reg.UC_ARM64_REG_X0,6)==args[:6]
print("short path does not read guest stack")
