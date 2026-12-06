#!/usr/bin/env python3
"""mlkem_xcheck — cross-check CICADA's ML-KEM-1024 against OpenSSL's, both directions, on the firmware's own objects.

The `mlkemkat` gate builds tests/mlkem_qemu.c with crypto-core/mlkem1024.c and the vendored code using the image's
Cortex-M4 flags and runs it under qemu-arm. This tool drives that harness (its keygen/encaps/decaps modes) against an
independent implementation, OpenSSL (3.5 or newer):

  A. OpenSSL makes the key pair; ours encapsulates to its public key; OpenSSL decapsulates: the secrets must agree.
  B. Ours makes the key pair; OpenSSL encapsulates to our public key; ours decapsulates: the secrets must agree.

Each direction runs ROUNDS times with fresh randomness, and each carries a control that must DISAGREE: the ciphertext
with one bit flipped (implicit rejection gives a different key), so equal outputs cannot come from a comparison that
proves nothing. A secret of all zeros is refused outright.

  mlkem_xcheck.py <harness.elf> <scratch dir>     run it (prints PASS or FAIL; exit status = failures)
  mlkem_xcheck.py --selftest                      a stub harness that returns a wrong secret must be reported FAIL
"""
import os, subprocess, sys, tempfile

ROUNDS = 3
SPKI_PREFIX = bytes.fromhex("30820632300b06096086480165030404030382062100")   # SubjectPublicKeyInfo of an ML-KEM-1024 key
EK, DK, CT = 1568, 3168, 1568


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def harness(h, *args):
    r = run(h + list(args))
    if r.returncode != 0:
        raise RuntimeError(f"harness {args[0]} rc={r.returncode}: {r.stdout.strip()[:200]} {r.stderr.strip()[:200]}")
    out = {}
    for ln in r.stdout.splitlines():
        p = ln.split()
        if len(p) == 2: out[p[0]] = bytes.fromhex(p[1])
        elif p == ["refused"]: out["refused"] = b"1"
    return out


def openssl(*args, check=True):
    r = run(["openssl"] + list(args))
    if check and r.returncode != 0:
        raise RuntimeError(f"openssl {' '.join(args[:2])} failed: {r.stderr.strip()[:200]}")
    return r


def xcheck(h, scratch):
    fails = []
    def note(ok, what):
        print(("  ok    " if ok else "  FAIL  ") + what)
        if not ok: fails.append(what)
    w = lambda name, data: (open(os.path.join(scratch, name), "wb").write(data), os.path.join(scratch, name))[1]
    for i in range(ROUNDS):
        # A: OpenSSL key pair, our encaps, OpenSSL decaps
        key = os.path.join(scratch, "k.pem"); openssl("genpkey", "-algorithm", "ML-KEM-1024", "-out", key)
        der = openssl("pkey", "-in", key, "-pubout", "-outform", "DER", "-out", os.path.join(scratch, "pub.der"))
        spki = open(os.path.join(scratch, "pub.der"), "rb").read()
        if spki[:len(SPKI_PREFIX)] != SPKI_PREFIX or len(spki) != len(SPKI_PREFIX) + EK:
            note(False, f"A{i}: OpenSSL's public key is not the expected SPKI ({len(spki)} B)"); continue
        ekf = w("ek.hex", spki[len(SPKI_PREFIX):].hex().encode())
        o = harness(h, "encaps", ekf, os.urandom(32).hex())
        if "ct" not in o or "ss" not in o: note(False, f"A{i}: our encaps refused OpenSSL's key"); continue
        ctf = w("ct.bin", o["ct"]); ssf = os.path.join(scratch, "ss.bin")
        openssl("pkeyutl", "-decap", "-inkey", key, "-in", ctf, "-secret", ssf)
        theirs = open(ssf, "rb").read()
        note(o["ss"] == theirs and any(o["ss"]), f"A{i}: OpenSSL decapsulates our ciphertext to our secret")
        bad = bytearray(o["ct"]); bad[100] ^= 1; ctf = w("ct.bin", bytes(bad))
        openssl("pkeyutl", "-decap", "-inkey", key, "-in", ctf, "-secret", ssf)
        note(open(ssf, "rb").read() != o["ss"], f"A{i} control: a flipped ciphertext bit makes OpenSSL's secret differ")
        # B: our key pair, OpenSSL encaps, our decaps
        o = harness(h, "keygen", os.urandom(32).hex(), os.urandom(32).hex())
        if len(o.get("ek", b"")) != EK or len(o.get("dk", b"")) != DK: note(False, f"B{i}: our keygen output"); continue
        pub = w("pub2.der", SPKI_PREFIX + o["ek"]); dkf = w("dk.hex", o["dk"].hex().encode())
        ctb, ssb = os.path.join(scratch, "ct2.bin"), os.path.join(scratch, "ss2.bin")
        openssl("pkeyutl", "-encap", "-pubin", "-keyform", "DER", "-inkey", pub, "-out", ctb, "-secret", ssb)
        theirs = open(ssb, "rb").read(); ct = open(ctb, "rb").read()
        ctf = w("ct2.hex", ct.hex().encode())
        mine = harness(h, "decaps", dkf, ctf).get("ss", b"")
        note(mine == theirs and any(theirs), f"B{i}: we decapsulate OpenSSL's ciphertext to its secret")
        bad = bytearray(ct); bad[200] ^= 1; ctf = w("ct2.hex", bytes(bad).hex().encode())
        note(harness(h, "decaps", dkf, ctf).get("ss", b"") != theirs, f"B{i} control: a flipped ciphertext bit makes our secret differ")
    print(f"mlkem_xcheck: {'PASS' if not fails else 'FAIL'} — {ROUNDS} rounds each way against {openssl('version').stdout.strip()}"
          + (f"; {len(fails)} failed" if fails else "; every control disagreed as it must"))
    return len(fails)


def selftest():
    # a stub harness that answers every mode plausibly but with a wrong shared secret: xcheck must report FAIL
    with tempfile.TemporaryDirectory() as d:
        stub = os.path.join(d, "stub.py")
        open(stub, "w").write(
            "import sys,os\n"
            "m=sys.argv[1]\n"
            "if m=='encaps': print('ct '+os.urandom(1568).hex()); print('ss '+os.urandom(32).hex())\n"
            "elif m=='keygen': print('ek '+os.urandom(1568).hex()); print('dk '+os.urandom(3168).hex())\n"
            "elif m=='decaps': print('ss '+os.urandom(32).hex())\n")
        try:
            n = xcheck([sys.executable, stub], d)
        except RuntimeError as e:
            n = 1; print("  (stub refused by OpenSSL:", str(e)[:80], ")")
    ok = n > 0
    print("mlkem_xcheck selftest:", "PASS — a wrong secret is reported FAIL" if ok else "FAIL — a wrong secret passed")
    return 0 if ok else 1


def main(a):
    if a[:1] == ["--selftest"]:
        return selftest()
    if len(a) != 2:
        print(__doc__); return 2
    if "ML-KEM-1024" not in openssl("list", "-kem-algorithms", check=False).stdout:
        print("mlkem_xcheck: FAILED — this OpenSSL has no ML-KEM-1024 (needs 3.5 or newer)"); return 1
    os.makedirs(a[1], exist_ok=True)
    try:
        return xcheck(["qemu-arm", "-cpu", "cortex-a15", a[0]], a[1])
    except RuntimeError as e:
        print("mlkem_xcheck: FAILED —", e); return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
