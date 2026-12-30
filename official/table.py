"""Trimmed means of the official runs, both orders. usage: table.py OUT"""
import glob, json, os, re, sys
out, t = sys.argv[1], {}
for f in glob.glob(out + "/*/*.out"):
    kind, order = os.path.basename(os.path.dirname(f)).split("-")
    raw = open(f, encoding="utf-8", errors="replace").read()
    i = raw.rfind('{\n  "results"')
    if i < 0:
        continue
    times = sorted(json.loads(raw[i:])["results"][0]["times"])
    name = re.sub(r"-20\d{12}\.out$", "", os.path.basename(f))
    t.setdefault(name, {})[kind, order] = sum(times[1:-1]) / (len(times) - 2)
cols = [("1b", "first"), ("1b", "second"), ("10k", "first"), ("10k", "second")]
print(f"{'program':16}" + "".join(f"{k + ' ' + o:>13}" for k, o in cols))
for n, r in sorted(t.items(), key=lambda x: min(x[1].get(cols[0], 99), x[1].get(cols[1], 99))):
    print(f"{n:16}" + "".join(f"{r[c]:13.3f}" if c in r else f"{'-':>13}" for c in cols))
