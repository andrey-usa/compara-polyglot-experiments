#!/usr/bin/env bash
# The scan alone, over one megabyte again and again: ns per eight rows and thread, best of five.
# usage: compute.sh DATA ROWS  < lines of  NAME | SOURCE | FLAGS
data=$1 rows=$2; mkdir -p vb; mapfile -t L
for l in "${L[@]}"; do IFS='|' read -r n s f <<< "$l"; clang -O3 -march=native -w -DMODE=2 $f $s -o vb/cc-${n// /} -lpthread & done; wait
for l in "${L[@]}"; do n=${l%% *}; for t in 1 2 4; do
  best=$(for i in 1 2 3 4 5; do T=$t V=1 vb/cc-$n "$data" 2>&1 > /dev/null | awk '/scan/{print $2}'; done | sort -g | head -1)
  printf '%-14s T=%d %6.1f ns\n' "$n" "$t" "$(echo "$best $rows $t" | awk '{print $1*1e9*8*$3/$2}')"; done; done
