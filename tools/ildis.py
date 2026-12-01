"""ildis — disassemble a single .NET CIL method body from a CPS assembly.

The follow-up to enum3.py: once that names a method of interest, this prints its CIL instructions
(dnfile + dncil), resolving string tokens so the literals a keying path uses are readable.

Usage: ildis.py <assembly.dll> <method-rva-or-name>   (needs `dnfile` and `dncil`)
"""
import dnfile, sys
from dncil.cil.body import CilMethodBody
from dncil.cil.body.reader import CilMethodBodyReaderBase
from dncil.clr.token import Token, StringToken

class R(CilMethodBodyReaderBase):
    def __init__(self, pe, rva):
        self.pe=pe; self.offset=pe.get_offset_from_rva(rva)
    def read(self,n):
        d=self.pe.get_data(self.pe.get_rva_from_offset(self.offset),n); self.offset+=n; return d
    def tell(self): return self.offset
    def seek(self,o): self.offset=o; return o

def resolve(pe, tok):
    md=pe.net.mdtables
    if isinstance(tok,StringToken):
        try: return '"%s"' % pe.net.user_strings.get(tok.rid).value.replace("\n","\\n")
        except Exception: return "str?"
    t=tok.table; rid=tok.rid
    try:
        if t==0x06: return "M:"+str(md.MethodDef.rows[rid-1].Name)
        if t==0x0A:
            r=md.MemberRef.rows[rid-1]; 
            return "R:"+str(r.Name)
        if t==0x04: return "F:"+str(md.Field.rows[rid-1].Name)
        if t==0x01: return "T:"+str(md.TypeRef.rows[rid-1].TypeName)
        if t==0x02: return "T:"+str(md.TypeDef.rows[rid-1].TypeName)
        if t==0x2b: return "spec"
    except Exception as e: return f"{t:#x}/{rid}?"
    return f"{t:#x}/{rid}"

def dis(pe, rva, name):
    print(f"\n===== {name} @ {hex(rva)} =====")
    try:
        body=CilMethodBody(R(pe,rva))
    except Exception as e:
        print("  body err",e); return
    for ins in body.instructions:
        op=ins.opcode.name
        operand=""
        if isinstance(ins.operand,(Token,StringToken)):
            operand=resolve(pe,ins.operand)
        elif ins.operand is not None:
            operand=str(ins.operand)
        # only print interesting opcodes to cut noise
        if op in ("nop",) : continue
        print(f"  {ins.offset:04x} {op:<12} {operand}")

pe=dnfile.dnPE(sys.argv[1])
# args: pairs of rva,name
args=sys.argv[2:]
for i in range(0,len(args),2):
    dis(pe,int(args[i],16),args[i+1])
