#!/usr/bin/env bash
# ns per eight rows and thread for growing parts of the loop. usage: piece.sh PIECE.c DATA
mkdir -p vb; while IFS='|' read -r n f; do clang -O3 -march=native -w $f $1 -o vb/p -lpthread && printf '%-40s one %6s   four %6s\n' "$n" "$(vb/p $2 1)" "$(vb/p $2 4)"; done <<'L'
to parse, vector advance        | -DSTAGE=4 -DVADV=1
 and a test per row             | -DSTAGE=4 -DVADV=1 -DTESTG=1
+ hash                          | -DSTAGE=5 -DVADV=1
+ names, all slots              | -DSTAGE=6 -DVADV=1
+ names, 64 slots               | -DSTAGE=6 -DVADV=1 -DSLOTS=64
+ names, 256 slots              | -DSTAGE=6 -DVADV=1 -DSLOTS=256
+ sums, all slots               | -DSTAGE=7 -DVADV=1
+ sums, 64 slots                | -DSTAGE=7 -DVADV=1 -DSLOTS=64
+ sums, 256 slots               | -DSTAGE=7 -DVADV=1 -DSLOTS=256
+ sums, all slots, branch       | -DSTAGE=8 -DVADV=1
scalar: + names, all slots      | -DSTAGE=6
scalar: + names, 64 slots       | -DSTAGE=6 -DSLOTS=64
scalar: + sums, all slots       | -DSTAGE=7
scalar: + sums, 64 slots        | -DSTAGE=7 -DSLOTS=64
L
