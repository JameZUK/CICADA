#!/usr/bin/env python3
"""captime.py — timestamp and index EVERY captured artefact so sources can be compared.

WHY THIS EXISTS
    Bare .bin captures carry no time reference, so relating the oracle's ring to the transmitter's own
    counters means inferring order from ring position — and that inference goes wrong (a rate test fooled
    by constant SCT filler; a stale dump silently reported as fresh because only the file's EXISTENCE was
    checked, not its content). Timestamps and content hashes turn both of those into detectable errors
    instead of silent ones.

WHAT IT GUARANTEES
    * every artefact gets UTC wall time, a monotonic offset from session start, size and sha256
    * every event (key-down, key-up, read start/end) is on the SAME monotonic clock as the artefacts
    * a manifest.jsonl per session, append-only, one JSON object per line — trivially diffable and
      joinable against any other source that records wall time
    * FRESHNESS IS ENFORCED: `record()` refuses an artefact whose sha256 equals the previous one from
      the same source unless explicitly allowed, so a stale re-read cannot masquerade as a new capture

RING RECORD TIMING (honest approximation, labelled as such)
    The firmware stores no per-record timestamp, so exact per-packet times are NOT available. But the
    ring is strictly sequential and `total` is monotonic, so with two reads bracketing an interval we
    know how many packets were produced and when the interval began and ended. `interpolate()` uses
    that to assign each record an ESTIMATED time, and every value it returns is marked estimated —
    it must never be presented as measured. Getting true per-record time needs a firmware change
    (a free-running counter stored in each record); this is the honest interim.
"""
import json, os, time, hashlib, datetime


def _utc(ts):
    return datetime.datetime.fromtimestamp(ts, datetime.timezone.utc).isoformat(timespec="milliseconds")


class Session:
    def __init__(self, root, name=None, meta=None):
        self.t0_wall = time.time()
        self.t0_mono = time.monotonic()
        self.name = name or ("cap_" + datetime.datetime.fromtimestamp(
            self.t0_wall, datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ"))
        self.dir = os.path.join(root, self.name)
        os.makedirs(self.dir, exist_ok=True)
        self.manifest = os.path.join(self.dir, "manifest.jsonl")
        self._last_hash = {}
        self._emit("session_start", {"meta": meta or {}, "t0_utc": _utc(self.t0_wall)})

    # ---- clocks -------------------------------------------------------------------------------
    def now(self):
        """(wall, offset-from-session-start). One clock for events AND artefacts, so they join."""
        m = time.monotonic()
        return self.t0_wall + (m - self.t0_mono), m - self.t0_mono

    def _emit(self, kind, obj):
        wall, off = self.now() if kind != "session_start" else (self.t0_wall, 0.0)
        rec = {"kind": kind, "t_utc": _utc(wall), "t_off": round(off, 3)}
        rec.update(obj)
        with open(self.manifest, "a") as f:
            f.write(json.dumps(rec) + "\n")
        return rec

    # ---- api ----------------------------------------------------------------------------------
    def event(self, name, **meta):
        """A timestamped point with no file — key-down, key-up, read-start, whatever."""
        return self._emit("event", {"name": name, "meta": meta})

    def span(self, name, **meta):
        return _Span(self, name, meta)

    def record(self, name, path, source, allow_duplicate=False, **meta):
        """Index a captured file. Refuses a byte-identical repeat from the same source."""
        if not os.path.exists(path):
            raise RuntimeError("capture %r: file does not exist: %s" % (name, path))
        data = open(path, "rb").read()
        h = hashlib.sha256(data).hexdigest()
        if not allow_duplicate and self._last_hash.get(source) == h:
            raise RuntimeError(
                "capture %r from source %r is BYTE-IDENTICAL to the previous one (sha %s).\n"
                "This is how a stale dump gets reported as a fresh capture — refusing.\n"
                "If the repeat is genuine, pass allow_duplicate=True." % (name, source, h[:16]))
        self._last_hash[source] = h
        dest = os.path.join(self.dir, os.path.basename(path))
        if os.path.abspath(dest) != os.path.abspath(path):
            with open(dest, "wb") as f:
                f.write(data)
        return self._emit("artefact", {"name": name, "source": source, "file": os.path.basename(dest),
                                       "bytes": len(data), "sha256": h, "meta": meta})

    def note(self, text, **meta):
        return self._emit("note", {"text": text, "meta": meta})


class _Span:
    def __init__(self, sess, name, meta):
        self.s, self.name, self.meta = sess, name, meta
    def __enter__(self):
        self.t = self.s.now()[1]
        self.s.event(self.name + ":start", **self.meta)
        return self
    def __exit__(self, *a):
        self.s.event(self.name + ":end", duration_s=round(self.s.now()[1] - self.t, 3), **self.meta)
        return False


def interpolate(t_start, t_end, total_start, total_end, n_records):
    """ESTIMATED per-record times for the newest `n_records` of a ring.

    The firmware stores no per-record timestamp. Given two `total` readings bracketing an interval,
    packets were produced at an average rate over it; the newest n are laid back across that span.
    Returns (t_est, rate). EVERY consumer must label these ESTIMATED — the ring is sequential so the
    ORDER is exact, but the times are not measured and must never be reported as if they were.
    """
    produced = total_end - total_start
    dt = max(1e-6, t_end - t_start)
    rate = produced / dt
    if produced <= 0 or n_records <= 0:
        return [], rate
    n = min(n_records, produced)
    # newest record sits at t_end; walk backwards at the mean inter-packet interval
    step = dt / max(1, produced)
    return [t_end - (n - 1 - i) * step for i in range(n)], rate
