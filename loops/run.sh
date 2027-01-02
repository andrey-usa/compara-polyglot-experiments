#!/bin/bash
# The main loop alone over 1 MB of rows: time stamp cycles per eight rows, for one copy and for one copy per CPU at once.
# The smallest of $1 interleaved rounds; "all" is the mean over the CPUs.
cd "$(dirname "$0")"; n=$(nproc)
clang -O2 gen.c -o gen -lm && ./gen names413.txt 100000 > data.txt
P="ref bal abs madd shuf sm all loose late"
for p in $P; do
  clang -w -O3 -march=native -fno-pie -no-pie -DFREQ=1 -DLOOSE=1 -DPAT=500 $p.c -o $p -lpthread &
done; wait
clang -w -O3 -march=x86-64-v3 -fno-pie -no-pie -DFREQ=1 ref.c -o v3 -lpthread
clang -w -O3 -march=x86-64-v3 -fno-pie -no-pie -DFREQ=1 all.c -o all-v3 -lpthread
clang -w -O3 -march=x86-64-v3 -fno-pie -no-pie -DFREQ=1 -DLOOSE=1 -DPAT=500 loose.c -o loose-v3 -lpthread
P="$P v3 all-v3 loose-v3"
for r in $(seq "$1"); do for p in $P; do
  taskset -c 1 ./$p data.txt 1024 | awk '{print $2, "one", $0}'
  for c in $(seq 0 $((n - 1))); do taskset -c $c ./$p data.txt 1024 > out.$c & done; wait
  cat out.* | awk '{s += $2} END {print s / NR, "all", $0}'
done; done | awk '{k = $3; sub(".*/", "", k); i = $2 " " k; if (!(i in m) || $1 < m[i]) m[i] = $1; if (!(k in o)) {o[k] = ++n; q[n] = k}}
  END {for (i = 1; i <= n; i++) {k = q[i]; printf "%-9s one %6.1f %+5.1f%%   all %6.1f %+5.1f%%\n", k, m["one " k], 100 * m["one " k] / m["one ref"] - 100, m["all " k], 100 * m["all " k] / m["all ref"] - 100}}'
