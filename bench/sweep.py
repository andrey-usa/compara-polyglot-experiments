"""Times build variants of one program side by side, each round in another order.
usage: sweep.py SPEC DATA ROUNDS [REFERENCE CMD...]   SPEC: lines of  NAME | SOURCE | FLAGS
wall: until our child exits; total: until all of its descendants are gone; user, sys, faults: over all of them."""
import ctypes, hashlib, os, statistics as st, subprocess, sys, time
ctypes.CDLL(None).prctl(36, 1, 0, 0, 0)
spec, data, rounds, ref = sys.argv[1], os.path.abspath(sys.argv[2]), int(sys.argv[3]), sys.argv[4:]
os.makedirs("vb", exist_ok=True); ps = [("ref", [os.path.abspath(ref[0]), *ref[1:]])] if ref else []; jobs = []
for l in open(spec):
    if l.strip() and l[0] != "#":
        n, s, f = (x.strip() for x in l.split("|"))
        if s[0] == "=": ps.append((n, [os.path.abspath(s[1:]), *f.split()])); continue
        b = os.path.abspath("vb/" + n); ps.append((n, [b, "{}"]))
        if not os.path.exists(b): jobs.append((n, subprocess.Popen(["clang", "-O3", "-march=native", "-w", *f.split(), s, "-o", b, "-lpthread"])))
        if len(jobs) % 4 == 0: [j.wait() for _, j in jobs]
for n, j in jobs:
    if j.wait(): sys.exit("build " + n)
r = {n: [] for n, _ in ps}; out = {}
for k in range(-1, rounds):
    for j in range(len(ps)):
        n, a = ps[(j + max(k, 0)) % len(ps)]; f = open("/dev/shm/o", "wb"); t = time.perf_counter()
        p = subprocess.Popen([x.replace("{}", data) for x in a], cwd=os.path.dirname(data), stdout=f, stderr=subprocess.PIPE if "-c" in n else None, env={**os.environ, "V": "1"} if "-c" in n else None); u = s = 0; m = 0; w = 0
        while True:
            try: pid, rc, ru = os.wait4(-1, 0)
            except ChildProcessError: break
            u += ru.ru_utime; s += ru.ru_stime; m += ru.ru_minflt
            if pid == p.pid: w = time.perf_counter() - t; p.returncode = rc
        T = time.perf_counter() - t; out.setdefault(n, set()).add(hashlib.sha256(open("/dev/shm/o", "rb").read()).hexdigest()[:8])
        if k >= 0: r[n].append((w, T, u, s, m))
good = out["ref"] if ref else None
print(f"{'':14}{'wall':>7}{'min':>7}{'total':>7}{'user':>6}{'sys':>6}{'faults':>8}")
for n, x in r.items():
    q = [st.median(c) for c in zip(*x)]
    print(f"{n:14}{q[0]:7.3f}{min(c[0] for c in x):7.3f}{q[1]:7.3f}{q[2]:6.2f}{q[3]:6.2f}{q[4]:8.0f} {'' if out[n] == good else 'other output'}")
