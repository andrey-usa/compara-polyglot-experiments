"""Swaps the stations of a 1BRC file for other cities from the challenge's own list, row for row.
usage: rename.py ROWS.txt weather_stations.csv SEED > names.map   (then: awk with the map)"""
import random, sys
rows, cities, seed = sys.argv[1], sys.argv[2], int(sys.argv[3])
old = set()
with open(rows, "rb") as f:
    for _ in range(300000):
        old.add(next(f).split(b";")[0])
pool = {l.split(b";")[0] for l in open(cities, "rb") if not l.startswith(b"#")} - old
pool = sorted(n for n in pool if 1 <= len(n) <= 26)
for a, b in zip(sorted(old), random.Random(seed).sample(pool, len(old))):
    sys.stdout.buffer.write(a + b";" + b + b"\n")
