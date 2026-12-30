#!/usr/bin/env bash
# usage: front.sh FRONT.c DATA
mkdir -p vb; mapfile -t L <<'X'
0 two loads, crossed                  | -DWAY=0
1 one load, 8 bytes of temperature    | -DWAY=1
2 both ends from one mask             | -DWAY=2
3 the same, two compares              | -DWAY=3
4 one mask, temperature from the ;    | -DWAY=4
5 two loads, crossed, one mask        | -DWAY=5
6 one load, cursors in vectors        | -DWAY=6
X
i=0; for l in "${L[@]}"; do clang -O3 -march=native -w ${l#*|} $1 -o vb/p$i -lpthread & (( ++i % 4 )) || wait; done; wait
for r in 1 2 3; do i=0; for l in "${L[@]}"; do echo "$i $(vb/p$i $2 1 2>/dev/null) $(vb/p$i $2 4 2>/dev/null)"; ((++i)); done; done | sort -n | awk '{a[$1]=a[$1]" "$2;b[$1]=b[$1]" "$3} function med(s,x){split(s,x," "); if(x[1]>x[2]){t=x[1];x[1]=x[2];x[2]=t} if(x[2]>x[3])x[2]=x[3]; if(x[1]>x[2])x[2]=x[1]; return x[2]} END{for(i=0;i in a;i++)print i, med(a[i],x), med(b[i],x)}' | while read i a b; do printf '%-40s one %6s   four %6s\n' "${L[$i]%%|*}" $a $b; done
i=0; for l in "${L[@]}"; do vb/p$i $2 1 2>&1 >/dev/null; ((++i)); done; echo sums
