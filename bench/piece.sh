#!/usr/bin/env bash
# ns per eight rows and thread for growing parts of the loop. usage: piece.sh PIECE.c DATA
mkdir -p vb; mapfile -t L <<'X'
to parse, vector advance        | -DSTAGE=4 -DVADV=1
+ hash                          | -DSTAGE=5 -DVADV=1
+ names, all slots              | -DSTAGE=6 -DVADV=1
+ sums, all slots               | -DSTAGE=7 -DVADV=1
dense 512, scalar               | -DSTAGE=5 -DVADV=1 -DDENSE=512
dense 512, vector low and high  | -DSTAGE=5 -DVADV=1 -DDENSE=512 -DMM=1
dense 256, scalar               | -DSTAGE=5 -DVADV=1 -DDENSE=256
dense 256, vector low and high  | -DSTAGE=5 -DVADV=1 -DDENSE=256 -DMM=1
dense 16384, vector             | -DSTAGE=5 -DVADV=1 -DDENSE=16384 -DMM=1
scalar: to parse                | -DSTAGE=4
scalar: + hash                  | -DSTAGE=5
scalar: + names, all slots      | -DSTAGE=6
scalar: + sums, all slots       | -DSTAGE=7
scalar: dense 512, scalar       | -DSTAGE=5 -DDENSE=512
scalar: dense 512, vector       | -DSTAGE=5 -DDENSE=512 -DMM=1
X
i=0; for l in "${L[@]}"; do clang -O3 -march=native -w ${l#*|} $1 -o vb/p$i -lpthread & (( ++i % 4 )) || wait; done; wait
for r in 1 2 3; do i=0; for l in "${L[@]}"; do echo "$i $(vb/p$i $2 1) $(vb/p$i $2 4)"; ((++i)); done; done | sort -n | awk '{a[$1]=a[$1]" "$2;b[$1]=b[$1]" "$3} function med(s,x){split(s,x," "); if(x[1]>x[2]){t=x[1];x[1]=x[2];x[2]=t} if(x[2]>x[3])x[2]=x[3]; if(x[1]>x[2])x[2]=x[1]; return x[2]} END{for(i=0;i in a;i++)print i, med(a[i],x), med(b[i],x)}' | while read i a b; do printf '%-40s one %6s   four %6s\n' "${L[$i]%%|*}" $a $b; done
