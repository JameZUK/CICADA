"""enum3 — enumerate a .NET CPS assembly's types and methods, highlighting keying-related names.

Reads the Windows CPS/programmer DLLs with dnfile and lists every TypeDef plus the MethodDefs whose
names match the radio-control vocabulary (call/start/stop/keyup/connect/vocoder/scrambl/codec/
workmode/chipreset/send/transmit/enc...). The first pass of CPS RE: find WHERE keying lives before
disassembling it with ildis.py.

Usage: enum3.py <assembly.dll> [more.dll ...]   (needs the `dnfile` package)
"""
import dnfile, sys, re
kw=re.compile(r'call|start|stop|keyup|connect|vocoder|scrambl|codec|workmode|chipreset|send|transmit|encrypt|seed|sequence|ptt|\btx\b|dmr|launch|\binit',re.I)
for path in sys.argv[1:]:
    pe=dnfile.dnPE(path); md=pe.net.mdtables
    print(f"\n##### {path.split('/')[-1]}: types={len(md.TypeDef.rows)} methods={len(md.MethodDef.rows)}")
    print("  TYPES:", ", ".join(str(t.TypeName) for t in md.TypeDef.rows if str(t.TypeName)!="<Module>"))
    print("  -- keying methods:")
    for m in md.MethodDef.rows:
        mn=str(m.Name)
        if kw.search(mn):
            print(f"     {mn}  rva={hex(m.Rva) if m.Rva else 0}")
