"""Trimmed means of the official runs, both orders. usage: table.py OUT
Fails if a program that has to pass has no result; the others round some ties differently from the
baseline, which small files show, and evaluate.sh then leaves them out."""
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
lang = {"rows_c": "C", "rows_cpp": "C++", "austindonisan": "C", "rows_blood": "Blood", "rows_blood_safe": "Blood", "rows_zig": "Zig", "rows_odin": "Odin", "rows_java": "Java", "rows_java_c": "Java+C"}
java = {"thomaswue": "official 1b 1.535", "artsiomkorzun": "official 1b 1.587, 10k 2.957", "jerrinot": "official 1b 1.608"}
def show(names, note):
    print(f"{'program':16}{'':7}" + "".join(f"{k + ' ' + o:>13}" for k, o in cols))
    for n, r in sorted(((n, t[n]) for n in names), key=lambda x: min(x[1].get(cols[0], 99), x[1].get(cols[1], 99))):
        print(f"{n:16}{note(n)[0]:7}" + "".join(f"{r[c]:13.3f}" if c in r else f"{'-':>13}" for c in cols) + "   " + note(n)[1])
show([n for n in t if n not in java], lambda n: (lang.get(n, "Rust"), ""))
print("\nThe machine, against the times of the official one:")
show([n for n in t if n in java], lambda n: ("Java", java[n]))
must = ["thomaswue"] + [n for n in lang if n != "austindonisan"] + ["rows_rust", "rows_rust_safe"]
if lost := [f"{n} {k} {o}" for n in must for k, o in cols if (k, o) not in t.get(n, {})]:
    sys.exit("REJECTED, though they have to pass: " + ", ".join(lost))
