#!/usr/bin/env bash
# ns per eight rows and thread for growing parts of the loop. usage: piece.sh PIECE.c DATA
mkdir -p vb; while IFS='|' read -r n f; do clang -O3 -march=native -w $f $1 -o vb/p -lpthread && printf '%-34s one %6s   four %6s\n' "$n" "$(vb/p $2 1)" "$(vb/p $2 4)"; done <<'L'
find + scalar advance        | -DSTAGE=0 -DFIND=0 -DSZ=1000000 -DSTAG=520
the same, in L1              | -DSTAGE=0 -DFIND=0 -DSZ=16000 -DSTAG=72
the same, lanes 128 KB apart | -DSTAGE=0 -DFIND=0 -DSZ=1048576 -DSTAG=0
find with 16 bytes           | -DSTAGE=0 -DFIND=1 -DSZ=1000000 -DSTAG=520
find with two words          | -DSTAGE=0 -DFIND=2 -DSZ=1000000 -DSTAG=520
+ load and mask the name     | -DSTAGE=1 -DFIND=0 -DSZ=1000000 -DSTAG=520
+ cross the eight rows       | -DSTAGE=2 -DFIND=0 -DSZ=1000000 -DSTAG=520
+ parse                      | -DSTAGE=3 -DFIND=0 -DSZ=1000000 -DSTAG=520
+ advance from the vectors   | -DSTAGE=4 -DFIND=0 -DSZ=1000000 -DSTAG=520
the same, in L1              | -DSTAGE=4 -DFIND=0 -DSZ=16000 -DSTAG=72
L
