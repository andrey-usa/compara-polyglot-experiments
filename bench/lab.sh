#!/usr/bin/env bash
# The scan alone over one megabyte of rows, one thread and one per CPU: ns per eight rows and thread.
# usage: lab.sh DATA < lines of  NAME | SOURCE | FLAGS      (each program reads the first megabyte again and again)
data=$1; mkdir -p vb; mapfile -t L; rows=$(head -c 1048576 "$data" | wc -l); export SIZE=$((600 << 20)); per=$((rows * 600)); n=0
for l in "${L[@]}"; do IFS="|" read -r a s f <<< "$l"; clang -O3 -march=native -w -DMODE=2 $f $s -o vb/l-${a// /} -lpthread & (( ++n % 4 )) || wait; done; wait
for r in 1 2 3 4 5; do for l in "${L[@]}"; do a=${l%% *}; for t in 1 4; do echo "$a $t $(T=$t V=1 vb/l-$a "$data" 2>&1 > /dev/null | awk '/scan/{print $2}')"; done; done; done |
  awk -v per=$per '{k=$1" "$2; if(!(k in m)||$3<m[k])m[k]=$3; if(!($1 in s)){s[$1]=1;o[++c]=$1}} END{for(i=1;i<=c;i++)printf "%-16s one thread %6.1f ns   four %6.1f ns\n",o[i],m[o[i]" 1"]*8e9/per,m[o[i]" 4"]*4*8e9/per}'
