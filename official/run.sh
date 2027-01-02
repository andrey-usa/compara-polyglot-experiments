#!/usr/bin/env bash
# The official evaluation of the One Billion Row Challenge for the programs here, the best of the contest
# and the best public one in C. The three best Java entries also check the machine: no
# other language has official times. Everything the challenge fixes is taken from its own
# repository: data generators, expected output, test.sh, evaluate.sh and evaluate_10K.sh.
#
# usage, as root:   ROWS=1000000000 CPUS=0-7 official/run.sh
# The judged runs were made on a Hetzner AX161 (EPYC 7502P, 128 GB, SMT and turbo off), with
# everything on a RAM disk. There the winner took 1.535 s, the second 1.587 s and the third 1.608 s;
# a machine that gives those times again is a fair stand-in.
set -euo pipefail
# Without a UTF-8 locale the baseline writes "?" for every letter outside ASCII into the expected
# output, and then every correct program is rejected.
export LC_ALL=C.UTF-8
ROWS=${ROWS:-1000000000} ROWS10K=${ROWS10K:-$ROWS} CPUS=${CPUS:-0-7}
HERE=$(cd "$(dirname "$0")/.." && pwd) RAM=${RAM:-/mnt/1brc} OUT=${OUT:-$HERE/out}
COMMIT=db064194be375edc02d6dbcd21268ad40f7e2869
JAVA=(thomaswue artsiomkorzun jerrinot)
OTHER=(rows_c rows_cpp rows_rust rows_zig rows_odin rows_blood rows_rust_safe rows_blood_safe rows_java rows_java_c austindonisan)
mkdir -p "$OUT"

say() { echo; echo "=== $*"; }

say "Machine"
# As on the evaluation machine, where it can be set; evaluate.sh warns otherwise. KEEP_SMT=1 is for
# small machines that would be left with fewer cores than CPUS names.
[ -n "${KEEP_SMT:-}" ] || { echo off > /sys/devices/system/cpu/smt/control; } 2>/dev/null || true
{ echo 0 > /sys/devices/system/cpu/cpufreq/boost; } 2>/dev/null || true
sysctl -qw vm.swappiness=10 || true
{
  lscpu | grep -E '^(Model name|CPU\(s\)|Thread|Core|Socket|NUMA|L2|L3|CPU max|BogoMIPS|Hypervisor)' || true
  echo "smt: $(cat /sys/devices/system/cpu/smt/active 2>/dev/null) boost: $(cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null) governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
  echo "thp: $(cat /sys/kernel/mm/transparent_hugepage/enabled) shmem: $(cat /sys/kernel/mm/transparent_hugepage/shmem_enabled)"
  dmidecode -t memory 2>/dev/null | grep -E '^\s(Size|Speed|Configured Memory Speed):' | sort | uniq -c
  uname -r; . /etc/os-release; echo "$PRETTY_NAME"; free -m | sed -n 2p
} 2>/dev/null | tee "$OUT/machine.txt"

say "Tools"
if command -v apt-get > /dev/null; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get -qq update; apt-get -qq install -y ca-certificates procps git curl unzip zip jq bc numactl hyperfine clang gcc g++ zlib1g-dev python3 xz-utils sudo dmidecode > /dev/null
  apt-get -qq install -y --no-install-recommends clang-20 > /dev/null || echo "no clang-20"
else
  dnf -q install -y git curl unzip zip jq bc numactl hyperfine clang gcc zlib-devel python3 diffutils xz > /dev/null
fi
command -v rustup > /dev/null || { curl -fsSL https://sh.rustup.rs | sh -s -- -y -q --profile minimal; . "$HOME/.cargo/env"; }
rustup -q toolchain install stable --profile minimal; rustup -q default stable
[ -d "$HOME/.sdkman" ] || curl -fsSL https://get.sdkman.io | bash > /dev/null
jdk() { # version URL: the JDKs of the evaluation; sdkman no longer offers all of them
  local d="$HOME/.sdkman/candidates/java/$1"
  [ -d "$d" ] && return
  mkdir -p "$d"; curl -fsSL --retry 3 "$2" | tar -xz -C "$d" --strip-components 1
}
jdk 21.0.1-open https://download.java.net/java/GA/jdk21.0.1/415e3f918a1f4062a0074a2794853d0d/12/GPL/openjdk-21.0.1_linux-x64_bin.tar.gz
jdk 21.0.2-graal https://download.oracle.com/graalvm/21/archive/graalvm-jdk-21.0.2_linux-x64_bin.tar.gz
# sdkman puts only what `current` names on the PATH, and only when it starts
ln -sfn 21.0.1-open "$HOME/.sdkman/candidates/java/current"

say "RAM disk"
mountpoint -q "$RAM" || { mkdir -p "$RAM"; mount -t tmpfs -o size=90% tmpfs "$RAM"; }
findmnt -no FSTYPE,OPTIONS "$RAM" | tee -a "$OUT/machine.txt"
cd "$RAM"
[ -d 1brc ] || git clone -q https://github.com/gunnarmorling/1brc
cd 1brc; git checkout -q "$COMMIT"

taskset -c "$CPUS" true || { echo "CPUS=$CPUS are not all there: $(cat /sys/devices/system/cpu/online)"; exit 1; }

say "Programs"
threads=$(taskset -c "$CPUS" nproc)
cd "$HERE"; ONLY="rows-c rows-cpp rows-rust rows-zig rows-odin rows-blood rows-rust-safe rows-blood-safe rows-java rows-java-c austindonisan" bash bench/build.sh "$RAM/src" "$RAM/bin" 2>&1 | tee "$OUT/build.txt"; cd "$RAM/1brc"
# with the licence header that the project's build asks of every script
launch() { { sed -n 1,16p test.sh; echo; echo "$2"; } > "calculate_average_$1.sh"; chmod +x "calculate_average_$1.sh"; grep -q "^$1;" github_users.txt || echo "$1;$1" >> github_users.txt; }
launch rows_c "exec $RAM/bin/rows-c measurements.txt"
launch rows_cpp "exec $RAM/bin/rows-cpp measurements.txt"
launch rows_rust "exec $RAM/bin/rows-rust measurements.txt"
launch rows_zig "exec $RAM/bin/rows-zig measurements.txt"
launch rows_odin "exec $RAM/bin/rows-odin measurements.txt"
launch rows_blood "exec $RAM/bin/rows-blood measurements.txt"
launch rows_rust_safe "exec $RAM/bin/rows-rust-safe measurements.txt"
launch rows_blood_safe "exec $RAM/bin/rows-blood-safe measurements.txt"
launch rows_java "exec $RAM/bin/rows-java measurements.txt"
launch rows_java_c "exec $RAM/bin/rows-java-c measurements.txt"
launch austindonisan "exec $RAM/bin/austindonisan measurements.txt $threads"
# Only what a smaller machine or file forces is changed in the official scripts.
sed -i "s/--physcpubind=0-7 hyperfine/--physcpubind=$CPUS hyperfine/" evaluate.sh evaluate_10K.sh
git diff --stat -- evaluate.sh evaluate_10K.sh test.sh tocsv.sh | tee -a "$OUT/machine.txt"

say "Data: $ROWS rows, $ROWS10K with 10,000 stations"
set +u; . "$HOME/.sdkman/bin/sdkman-init.sh"; sdk use java 21.0.1-open; set -u
java -version 2>&1 | grep -q '"21.0.1"' || { echo "not the evaluation's Java: $(command -v java)"; exit 1; }
./mvnw --quiet clean verify -DskipTests
make() { # generator rows file
  [ -f "$3.out" ] && return
  "./$1" "$2" | tail -1; mv "$4" "$3.txt"
  ln -sf "$3.txt" measurements.txt; ./calculate_average_baseline.sh > "$3.tmp"; rm measurements.txt
  LC_ALL=C grep -q $'[\x80-\xff]' "$3.tmp" || { echo "the expected output of $3 has lost its non-ASCII names"; exit 1; }
  mv "$3.tmp" "$3.out"
}
make create_measurements.sh "$ROWS" measurements_1B measurements.txt
make create_measurements3.sh "$ROWS10K" measurements_10K_1B measurements3.txt
ls -la measurements_*

evaluate() { # script name programs...
  local s=$1 n=$2; shift 2
  say "$n: $s $*"
  "./$s" "$@" 2>&1 | tee "$OUT/$n.log" | sed -n '/Summary/,$p;/FAIL/p;/WARNING/p'
  mkdir -p "$OUT/$n"
  if ! mv ./*-20*.out "$OUT/$n/" 2>/dev/null || grep -q 'FAILURE' "$OUT/$n.log"; then
    echo "--- a program failed, the whole log:"; cat "$OUT/$n.log"
  fi
}
if [ -f "$OUT/done" ]; then echo "already evaluated"; exit; fi
evaluate evaluate.sh 1b-first "${JAVA[@]}" "${OTHER[@]}"
evaluate evaluate.sh 1b-second $(printf '%s\n' "${JAVA[@]}" "${OTHER[@]}" | tac)   # the other way round, against drift
evaluate evaluate_10K.sh 10k-first "${JAVA[@]}" "${OTHER[@]}"
evaluate evaluate_10K.sh 10k-second $(printf '%s\n' "${JAVA[@]}" "${OTHER[@]}" | tac)
# ends with an error if a program that has to pass was rejected
python3 "$HERE/official/table.py" "$OUT" | tee "$OUT/table.txt"
touch "$OUT/done"
