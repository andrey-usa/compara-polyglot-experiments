#!/bin/bash
# The main loop alone over 1 MB of rows: time stamp cycles per eight rows, in one thread and in one thread per CPU at once.
# The smallest of $1 interleaved rounds.
cd "$(dirname "$0")"; n=$(nproc)
clang -O2 gen.c -o gen -lm && ./gen names413.txt 100000 > data.txt
P=$(ls *.c | sed 's/\.c$//' | grep -vx -e gen -e ref)
P="ref $P"
for p in $P; do clang -w -O3 -march=native -fno-pie -no-pie -DLOOSE=1 -DPAT=500 $p.c -o $p -lpthread & done; wait
for r in $(seq "$1"); do for p in $P; do for t in 1 "$n"; do echo "$t $(./$p data.txt $t)"; done; done; done |
  awk '{sub("./", "", $2); i = $1 " " $2; if (!(i in m) || $3 < m[i]) m[i] = $3; if (!($2 in o)) {o[$2] = ++n; q[n] = $2} if ($1 > t) t = $1}
  END {for (i = 1; i <= n; i++) {k = q[i]; a = m["1 " k]; b = m[t " " k]; printf "%-9s one %6.1f %+5.1f%%   all %6.1f %+5.1f%%\n", k, a, 100 * a / m["1 ref"] - 100, b, 100 * b / m[t " ref"] - 100}}'
