#!/usr/bin/env python3
"""Reusable capstone harness for D868/D878 (GD32F303, Cortex-M4 Thumb) firmware RE.
Usage: import, or `python3 re_harness.py <file.bin> <base_hex> [reset|vectors|dis <addr>]`."""
import sys, struct
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS

CM_VEC = {0:"InitSP",1:"Reset",2:"NMI",3:"HardFault",4:"MemManage",5:"BusFault",
          6:"UsageFault",11:"SVCall",12:"DebugMon",14:"PendSV",15:"SysTick"}

class FW:
    def __init__(self, path, base):
        self.data = open(path,"rb").read(); self.base = base
        self.md = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS); self.md.detail = True
    def off(self, addr): return addr - self.base
    def u32(self, addr): return struct.unpack_from("<I", self.data, self.off(addr))[0]
    def inrange(self, addr): return 0 <= self.off(addr) < len(self.data)
    def vectors(self, n=48):
        return [(i, self.u32(self.base + 4*i)) for i in range(n)]
    def dis(self, addr, count=128, stop_on_return=True):
        a = addr & ~1; code = self.data[self.off(a): self.off(a)+count*2+8]
        out = []
        for ins in self.md.disasm(code, a):
            out.append(ins)
            m, o = ins.mnemonic, ins.op_str
            if stop_on_return and ((m=="bx" and "lr" in o) or m=="pop" and "pc" in o):
                break
            if len(out) >= count: break
        return out
    def show(self, addr, count=64, stop_on_return=True):
        for ins in self.dis(addr, count, stop_on_return):
            print(f"  {ins.address:08x}: {ins.mnemonic:<8} {ins.op_str}")
    def find_word(self, value):
        """all addresses whose little-endian word == value"""
        v = struct.pack("<I", value); hits=[]; i=self.data.find(v)
        while i!=-1:
            if i%4==0: hits.append(self.base+i)
            i=self.data.find(v, i+1)
        return hits

def vectors_named(fw, n=32):
    print(f"  vector table @ {fw.base:#x}:")
    for i,val in fw.vectors(n):
        name = CM_VEC.get(i, f"IRQ{i-16}" if i>=16 else f"vec{i}")
        print(f"    [{i:2}] {name:<10} {val:#010x}")

if __name__ == "__main__":
    fw = FW(sys.argv[1], int(sys.argv[2],16))
    cmd = sys.argv[3] if len(sys.argv)>3 else "vectors"
    if cmd=="vectors": vectors_named(fw)
    elif cmd=="reset": fw.show(fw.u32(fw.base+4), 80)
    elif cmd=="dis": fw.show(int(sys.argv[4],16), int(sys.argv[5]) if len(sys.argv)>5 else 64)
