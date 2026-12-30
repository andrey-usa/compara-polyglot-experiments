#!/usr/bin/env python3
"""Interleaved wall/CPU/RSS bench for 1BRC programs, with output checks.

usage: bench.py CONFIG.json DATA ROUNDS OUT.json

wall  = until the process we started exits (what `time`, hyperfine and the
        official 1BRC evaluation see)
total = until every descendant is gone. Programs that fork and let the parent
        exit first leave the unmap of the file outside `wall`; this holds it.
cpu, rss = user+sys and peak RSS over all descendants (we are the subreaper).
"""
import ctypes, hashlib, json, os, re, signal, statistics, subprocess, sys, tempfile, threading, time

LIMIT = 20  # seconds a program may take before its whole process group is killed

ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0)  # PR_SET_CHILD_SUBREAPER


def run(c, data, cwd, out):
    argv = [a.replace("{data}", data) for a in c["argv"]]
    env = {**os.environ, **c.get("env", {})}
    with open(out, "wb") as f, open(out + ".err", "wb") as e:
        t0 = time.perf_counter()
        p = subprocess.Popen(argv, cwd=cwd, stdout=f, stderr=e, env=env, start_new_session=True)
        timer = threading.Timer(LIMIT, os.killpg, (p.pid, signal.SIGKILL))
        timer.start()
        cpu = rss = 0
        wall = status = None
        while True:
            try:
                pid, st, ru = os.wait4(-1, 0)
            except ChildProcessError:
                break
            now = time.perf_counter()
            cpu += ru.ru_utime + ru.ru_stime
            rss = max(rss, ru.ru_maxrss)
            if pid == p.pid:
                wall, status = now - t0, os.waitstatus_to_exitcode(st)
        total = time.perf_counter() - t0
        timer.cancel()
    p.returncode = status
    return {"wall": wall, "total": total, "cpu": cpu, "rss_mb": rss / 1024, "rc": status}


def canon(raw):
    """{name: (min, mean, max)} in tenths, from any of the layouts in use."""
    s = raw.decode("utf-8", "replace").strip()
    rows = {}
    if s.startswith("{"):
        s = s[1:].rstrip()
        s = s[:-1] if s.endswith("}") else s
        items = [x for x in re.split(r"(?<=\.\d),\s+|\n", s) if x.strip()]
    else:
        items = [x for x in s.split("\n") if x.strip()]
    for it in items:
        it = it.strip().rstrip(",")
        m = re.match(r"^(.*?)\s*[=;:]\s*(-?\d+\.\d)\s*[/;,]\s*(-?\d+\.\d+)\s*[/;,]\s*(-?\d+\.\d)$", it, re.S)
        if not m:
            raise ValueError(f"unparsed row {it[:80]!r}")
        rows[m[1]] = tuple(round(float(v) * 10, 2) for v in m.groups()[1:])  # -0.0 == 0.0
    return rows


def compare(ref, got):
    miss = [k for k in ref if k not in got]
    extra = [k for k in got if k not in ref]
    # a mean printed with more decimals has to round to the reference's
    off = lambda a, b: a[0] != b[0] or a[2] != b[2] or abs(a[1] - b[1]) > (0 if b[1] == int(b[1]) else 0.5)
    bad = [k for k in ref if k in got and off(ref[k], got[k])]
    if not (miss or extra or bad):
        return "same values, own layout"
    ex = bad[0] if bad else (miss or extra)[0]
    return f"WRONG: {len(bad)} values, {len(miss)} missing, {len(extra)} extra (e.g. {ex}: want {ref.get(ex)} got {got.get(ex)})"


def summary(xs):
    s = sorted(xs)
    trim = s[1:-1] if len(s) > 2 else s
    return {"median": statistics.median(s), "min": s[0], "max": s[-1], "trimmed": sum(trim) / len(trim)}


def main():
    cfg, data, rounds, dest = json.load(open(sys.argv[1])), os.path.abspath(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
    cwd = os.path.dirname(data)
    tmp = tempfile.mkdtemp()
    cs, res = cfg["contenders"], {}
    ref = None
    for c in sorted(cs, key=lambda c: c["name"] != cfg["reference"]):  # warm-up + output check
        out = f"{tmp}/{c['name']}"
        r = run(c, data, cwd, out)
        raw = open(out, "rb").read()
        v = {"lang": c["lang"], "sha": hashlib.sha256(raw).hexdigest()[:12], "runs": []}
        try:
            if r["total"] >= LIMIT:
                raise ValueError(f"killed after {LIMIT}s: " + open(out + ".err", errors="replace").read()[-160:].strip())
            if r["rc"] != 0:
                raise ValueError(f"exit {r['rc']}: " + open(out + ".err", errors="replace").read()[-200:].strip())
            got = canon(raw)
            if ref is None:
                ref, refsha = got, v["sha"]
                v["check"] = f"reference, {len(got)} stations"
            else:
                v["check"] = "byte-identical" if v["sha"] == refsha else compare(ref, got)
        except ValueError as e:
            v["check"] = f"FAILED: {e}"
        res[c["name"]] = v
        print(f"check {c['name']:24} {r['wall']:.3f}s  {v['check']}", flush=True)
    live = [c for c in cs if c.get("timed", True) and not res[c["name"]]["check"].startswith("FAILED")]
    for i in range(rounds):  # rotate the order so no program always follows the same one
        k = i % len(live)
        order = live[k:] + live[:k]
        for c in order if i % 2 == 0 else order[::-1]:
            res[c["name"]]["runs"].append(run(c, data, cwd, f"{tmp}/o"))
    for v in res.values():
        if v["runs"]:
            for k in ("wall", "total", "cpu", "rss_mb"):
                v[k] = summary([r[k] for r in v["runs"]])
    json.dump(res, open(dest, "w"), indent=1)
    base = res[cfg["base"]]["wall"]["median"]
    print(f"\n{'program':24}{'lang':7}{'wall':>7}{'min':>7}{'1brc':>7}{'total':>7}{'cpu':>7}{'rss':>7}  vs   output")
    for n, v in sorted(((n, v) for n, v in res.items() if v["runs"]), key=lambda x: x[1]["wall"]["median"]):
        print(f"{n:24}{v['lang']:7}{v['wall']['median']:7.3f}{v['wall']['min']:7.3f}{v['wall']['trimmed']:7.3f}{v['total']['median']:7.3f}"
              f"{v['cpu']['median']:7.2f}{v['rss_mb']['median']:7.0f}  {v['wall']['median']/base:.2f} {v['check']}")


main()
