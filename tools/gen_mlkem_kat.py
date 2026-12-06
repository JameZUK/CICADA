#!/usr/bin/env python3
"""gen_mlkem_kat — write crypto-core/kat/mlkem1024_acvp.txt, the NIST ACVP ML-KEM-1024 vectors the `mlkemkat` gate runs.

NIST's ACVP-Server publishes the FIPS 203 test vectors as JSON (gen-val/json-files/ML-KEM-keyGen-FIPS203 and
ML-KEM-encapDecap-FIPS203, internalProjection.json). This tool selects a fixed, deterministic set of ML-KEM-1024 cases
from them and writes one case per line, in hex, for the firmware's qemu harness (firmware/monitor/tests/mlkem_qemu.c):

  keygen  <tcId> <d> <z> <sha256(ek)> <sha256(dk)>        KeyGen_internal(d, z); the full ek/dk are compared by hash
  encaps  <tcId> <ek> <m> <sha256(c)> <k>                 Encaps_internal(ek, m)
  decaps  <tcId> <valid 1|0> <dk> <c> <k>                 Decaps_internal(dk, c); valid 0 = a modified ciphertext,
                                                          whose k is the implicit-rejection key
  ekcheck <tcId> <pass 1|0> <ek>                          the FIPS 203 §7.2 modulus check
  dkcheck <tcId> <pass 1|0> <dk>                          the FIPS 203 §7.3 hash check

Selection: per group, the first N cases of each outcome in tcId order (keyGen 5, encapsulation 3, decapsulation 2 valid
+ 3 modified, encapsulationKeyCheck 2 pass + 3 fail, decapsulationKeyCheck 1 pass + 2 fail), so every outcome ACVP
tests is covered and a re-run on the same JSON writes the same file. The SHA-256 of each input JSON is recorded in the
header, beside the ACVP-Server commit given on the command line.

  gen_mlkem_kat.py <keyGen internalProjection.json> <encapDecap internalProjection.json> <acvp-commit> [out.txt]
  gen_mlkem_kat.py --selftest      a hand-made JSON pair: the right lines, in order; a missing group is refused
"""
import hashlib, json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "crypto-core", "kat", "mlkem1024_acvp.txt")
PSET = "ML-KEM-1024"


def sha(hexstr):
    return hashlib.sha256(bytes.fromhex(hexstr)).hexdigest()


def pick(tests, key, want, n):
    return [t for t in sorted(tests, key=lambda t: t["tcId"]) if t.get(key) is want][:n]


def lines_from(kg, ed):
    out = []
    groups = {(g["parameterSet"], g.get("function", "keyGen")): g for g in kg["testGroups"] + ed["testGroups"]}
    need = [(PSET, "keyGen"), (PSET, "encapsulation"), (PSET, "decapsulation"), (PSET, "encapsulationKeyCheck"),
            (PSET, "decapsulationKeyCheck")]
    for k in need:
        if k not in groups:
            raise SystemExit(f"gen_mlkem_kat: no {k[1]} group for {k[0]} in the JSON")
    for t in sorted(groups[(PSET, "keyGen")]["tests"], key=lambda t: t["tcId"])[:5]:
        out.append(f"keygen {t['tcId']} {t['d']} {t['z']} {sha(t['ek'])} {sha(t['dk'])}")
    for t in sorted(groups[(PSET, "encapsulation")]["tests"], key=lambda t: t["tcId"])[:3]:
        out.append(f"encaps {t['tcId']} {t['ek']} {t['m']} {sha(t['c'])} {t['k']}")
    dg = groups[(PSET, "decapsulation")]["tests"]
    for t in pick(dg, "testPassed", True, 2) + pick(dg, "testPassed", False, 3):
        out.append(f"decaps {t['tcId']} {1 if t['testPassed'] else 0} {t['dk']} {t['c']} {t['k']}")
    eg = groups[(PSET, "encapsulationKeyCheck")]["tests"]
    for t in pick(eg, "testPassed", True, 2) + pick(eg, "testPassed", False, 3):
        out.append(f"ekcheck {t['tcId']} {1 if t['testPassed'] else 0} {t['ek']}")
    kg2 = groups[(PSET, "decapsulationKeyCheck")]["tests"]
    for t in pick(kg2, "testPassed", True, 1) + pick(kg2, "testPassed", False, 2):
        out.append(f"dkcheck {t['tcId']} {1 if t['testPassed'] else 0} {t['dk']}")
    return out


def selftest():
    h = lambda n: "ab" * n
    kg = {"testGroups": [{"tgId": 3, "parameterSet": PSET, "tests": [
        {"tcId": i, "d": h(32), "z": h(32), "ek": h(4), "dk": h(4)} for i in (9, 2, 5, 7, 1, 3)]}]}
    ed = {"testGroups": [
        {"parameterSet": PSET, "function": "encapsulation", "tests": [{"tcId": i, "ek": h(2), "m": h(2), "c": h(2), "k": h(2)} for i in (4, 1, 2, 3)]},
        {"parameterSet": PSET, "function": "decapsulation", "tests": [{"tcId": i, "testPassed": i % 2 == 0, "dk": "01", "c": "02", "k": "03"} for i in range(1, 11)]},
        {"parameterSet": PSET, "function": "encapsulationKeyCheck", "tests": [{"tcId": i, "testPassed": i > 5, "ek": "04"} for i in range(1, 11)]},
        {"parameterSet": PSET, "function": "decapsulationKeyCheck", "tests": [{"tcId": i, "testPassed": i < 4, "dk": "05"} for i in range(1, 11)]}]}
    ok = True
    got = lines_from(kg, ed)
    kinds = [l.split()[0] for l in got]
    want = ["keygen"] * 5 + ["encaps"] * 3 + ["decaps"] * 5 + ["ekcheck"] * 5 + ["dkcheck"] * 3
    if kinds != want: print("  FAIL  the line kinds and counts:", kinds); ok = False
    if [int(l.split()[1]) for l in got[:5]] != [1, 2, 3, 5, 7]: print("  FAIL  keygen not first-5 in tcId order"); ok = False
    if [l.split()[2] for l in got[8:13]] != ["1", "1", "0", "0", "0"]: print("  FAIL  decaps not 2 valid then 3 modified"); ok = False
    if got[5].split()[4] != sha(h(2)): print("  FAIL  encaps carries the ciphertext's SHA-256"); ok = False
    del ed["testGroups"][1]
    try:
        lines_from(kg, ed); print("  FAIL  a missing decapsulation group was accepted"); ok = False
    except SystemExit:
        pass
    print("gen_mlkem_kat selftest:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main(a):
    if a[:1] == ["--selftest"]:
        return selftest()
    if len(a) < 3:
        print(__doc__); return 2
    kgp, edp, commit = a[0], a[1], a[2]
    out = a[3] if len(a) > 3 else OUT
    kg, ed = json.load(open(kgp)), json.load(open(edp))
    body = lines_from(kg, ed)
    hdr = ["# NIST ACVP ML-KEM-1024 vectors (FIPS 203), selected by tools/gen_mlkem_kat.py — do not edit by hand.",
           f"# ACVP-Server commit {commit}, gen-val/json-files/ML-KEM-{{keyGen,encapDecap}}-FIPS203/internalProjection.json",
           f"# sha256 keyGen {hashlib.sha256(open(kgp, 'rb').read()).hexdigest()}",
           f"# sha256 encapDecap {hashlib.sha256(open(edp, 'rb').read()).hexdigest()}",
           "# line formats: see the tool's docstring"]
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w") as f:
        f.write("\n".join(hdr + body) + "\n")
    print(f"gen_mlkem_kat: {len(body)} cases -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
