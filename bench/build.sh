#!/usr/bin/env bash
# Fetches every program at a fixed commit and builds it for this CPU into $BIN.
# usage: [ONLY="name name"] build.sh SRC BIN   (runs the builds side by side; a failed one is reported and left out)
set -uo pipefail
SRC=$(realpath -m "$1") BIN=$(realpath -m "$2") LOG=$(realpath -m "$1")/logs
mkdir -p "$SRC" "$BIN" "$LOG"
CLANG=$(command -v clang-17 || command -v clang-18 || command -v clang)
export RUSTFLAGS="-C target-cpu=native" CARGO_BUILD_JOBS=2 BLOOD_JOBS=2
export PATH="$SRC/blood-tc:$PATH"

get() { # repo commit dir [sparse path]
  git init -q "$SRC/$3" && cd "$SRC/$3" && git remote add origin "https://github.com/$1" || return 1
  if [ -n "${4:-}" ]; then git sparse-checkout set --no-cone $4; fi
  for i in 1 2 3; do git fetch -q --depth 1 ${4:+--filter=blob:none} origin "$2" && break; sleep 5; done
  git checkout -q FETCH_HEAD
}
one() { # `set -e` has no effect inside a && or || list, so the status is read apart
  local n=$1 rc; shift
  [[ -z "${ONLY:-}" || " $ONLY " == *" $n "* ]] || return 0
  ( set -e; "$@" ) > "$LOG/$n.log" 2>&1; rc=$?
  if [ $rc -eq 0 ]; then echo "built  $n"; else echo "FAILED $n"; tail -5 "$LOG/$n.log"; fi
}

ROOT=$PWD
rows_c() { "$CLANG" -O3 -march=native -fno-pie -no-pie "$ROOT/c/rows.c" -o "$BIN/rows-c" -lpthread; }
rows_c_before() { "$CLANG" -O3 -march=native -fno-pie -no-pie "$ROOT/bench/rows_before.c" -o "$BIN/rows-c-before" -lpthread; }
# the versions of an earlier commit, by the functions below
before() { # name, function, its arguments
  local name=$1 f=$2 out=$BIN; shift 2
  ROOT="$SRC/before" BIN="$SRC/before-bin/$name"; mkdir -p "$BIN"; "$f" "$@"
  cp "$BIN"/* "$out/$name"
}
# the same source, with a profile of its own from 2 M rows
rows_c_pgo() {
  local d="$SRC/pgo" f="-O3 -march=native -fno-pie -no-pie -Wno-everything"; mkdir -p "$d"
  python3 -c 'import random; r = random.Random(1); n = ["".join(r.choices("abcdefghijklmnopqrstuvwxyz ", k=r.randint(3, 20))) for _ in range(413)]; print("\n".join("%s;%.1f" % (r.choice(n), r.gauss(15, 12)) for _ in range(2000000)))' > "$d/train.txt"
  sed 's/_exit(0)/exit(0)/' "$ROOT/c/rows.c" > "$d/rows.c"
  "$CLANG" $f -fprofile-generate="$d/raw" "$d/rows.c" -o "$d/train" -lpthread; "$d/train" "$d/train.txt" > /dev/null
  "$(dirname "$(readlink -f "$CLANG")")/llvm-profdata" merge -o "$d/rows.profdata" "$d/raw"
  "$CLANG" $f -fprofile-use="$d/rows.profdata" "$d/rows.c" -o "$BIN/rows-c-pgo" -lpthread
}
rows_cpp() { "${CLANG/clang/clang++}" -std=c++20 -O3 -march=native -fno-pie -no-pie -static-libstdc++ -static-libgcc "$ROOT/cpp/rows.cpp" -o "$BIN/rows-cpp" -lpthread; }
rows_cpp_gcc() { g++ -std=c++20 -O3 -march=native -ffp-contract=off -fno-pie -no-pie -static-libstdc++ -static-libgcc "$ROOT/cpp/rows.cpp" -o "$BIN/rows-cpp-gcc" -lpthread; }
zig_tc() {
  [ ! -x "$SRC/zig-tc/zig" ] || return 0
  curl -fsSL --retry 3 -o "$SRC/zig.tar.xz" https://ziglang.org/download/0.17.1/zig-x86_64-linux-0.17.1.tar.xz
  echo "3581863e3cbcfd0fce0efc682ce7e9e93da96668a977791d356a26d2a7e9b17a  $SRC/zig.tar.xz" | sha256sum -c
  mkdir -p "$SRC/zig-tc" && tar -xJf "$SRC/zig.tar.xz" -C "$SRC/zig-tc" --strip-components=1
}
zig() { # name, mode
  zig_tc; "$SRC/zig-tc/zig" build-exe -O "$2" -mcpu=native -fllvm -fstrip "$ROOT/zig/rows.zig" -femit-bin="$BIN/$1"
}
# Odin has no release for this commit; so its compiler is built first
odin() {
  local sudo v; sudo=$([ "$(id -u)" = 0 ] || echo sudo)
  $sudo apt-get update -qq
  for v in 20 21 22 19; do $sudo apt-get install -y -qq --no-install-recommends llvm-$v-dev clang-$v && break; done
  get odin-lang/Odin 74db646d3732928a0c15389a53e55ae153494d79 odin-tc
  LLVM_CONFIG=llvm-config-$v CXX=clang++-$v ./build_odin.sh debug  # its own speed does not matter
  rows_odin rows-odin -no-bounds-check -disable-assert
}
rows_odin() { # name, flags
  local n=$1; shift
  "$SRC/odin-tc/odin" build "$ROOT/odin/rows.odin" -file -out:"$BIN/$n" -o:speed -microarch:native "$@" -reloc-mode:static -extra-linker-flags:-no-pie
}
# our own program needs a newer Blood than the official one, and goes after Odin, for the Clang 20 that is installed there: with 18 it is 4 % slower
rows_blood() {
  curl -fsSL --retry 3 -o "$SRC/blood28.tgz" https://github.com/anomalyco/blood/releases/download/v0.0.28/blood-0.0.28-linux-x86_64.tar.gz
  echo "6722f48ec0407017595c0539682077132385607710f1657e3766884a6483365b  $SRC/blood28.tgz" | sha256sum -c
  mkdir -p "$SRC/blood28-tc" && tar -xzf "$SRC/blood28.tgz" -C "$SRC/blood28-tc"
  blood28 "$ROOT/blood" rows-blood
}
blood28() { # source name
  export BLOOD_CC=$(command -v clang-20 || echo "$CLANG"); echo "with $BLOOD_CC"
  mkdir -p "$SRC/$2" && cp "$1"/*.blood "$SRC/$2/" && cd "$SRC/$2"
  BLOOD_CPU=native "$SRC/blood28-tc/blood" build rows.main --release -o "$BIN/$2"
}
# Without Unsafe: this CPU and x86-64-v3, and without the checks of the rows. The casts between vectors came with Blood 0.0.29.
blood29() {
  curl -fsSL --retry 3 -o "$SRC/blood29.tgz" https://github.com/anomalyco/blood/releases/download/v0.0.29/blood-0.0.29-linux-x86_64.tar.gz
  echo "9b79537d6096747979ea1d63d92a14aacd4a041ab8e1b4c6e8e74329ab421083  $SRC/blood29.tgz" | sha256sum -c
  mkdir -p "$SRC/blood29-tc" && tar -xzf "$SRC/blood29.tgz" -C "$SRC/blood29-tc"
}
rows_blood_safe() { # name, CPU, an edit of the source
  [ -x "$SRC/blood29-tc/blood" ] || blood29
  export BLOOD_CC=$(command -v clang-20 || echo "$CLANG"); echo "with $BLOOD_CC"
  mkdir -p "$SRC/$1" && cp "$ROOT"/blood-safe/*.blood "$SRC/$1/" && cd "$SRC/$1"
  edit "${3:-}" rows_safe.blood || return 1
  BLOOD_CPU=$2 "$SRC/blood29-tc/blood" build rows_safe.main --release -o "$BIN/$1"
}
blood_part() { # the same, from parts/
  [ -x "$SRC/blood29-tc/blood" ] || blood29
  export BLOOD_CC=$(command -v clang-20 || echo "$CLANG")
  mkdir -p "$SRC/part-$1" && cp "$ROOT"/blood-safe/*.blood "$SRC/part-$1/" && cp "$ROOT/parts/$1.blood" "$SRC/part-$1/rows_safe.blood" && cd "$SRC/part-$1"
  BLOOD_CPU=native "$SRC/blood29-tc/blood" build rows_safe.main --release -o "$BIN/rows-blood-safe-$1"
}
rows_rust_safe() { # the same; std::simd is not stable yet
  mkdir -p "$SRC/$1" && cp "$ROOT/rust/rows_safe.rs" "$SRC/$1/"; edit "${3:-}" "$SRC/$1/rows_safe.rs" || return 1
  RUSTC_BOOTSTRAP=1 rustc --edition 2021 -C opt-level=3 -C no-vectorize-slp -C target-cpu=$2 -C panic=abort -C codegen-units=1 -C relocation-model=static "$SRC/$1/rows_safe.rs" -o "$BIN/$1"
}
edit() { # an edit that changes nothing is an error
  [ -z "$1" ] || { cp "$2" "$2.before"; sed -i "$1" "$2"; ! cmp -s "$2" "$2.before" && rm "$2.before"; }
}
# the Clang that Blood is fastest with; Odin's build brings it too
clang20() { command -v clang-20 || { sudo apt-get update -qq; sudo apt-get install -y -qq --no-install-recommends clang-20; }; }
beowolx() { get beowolx/fast_1brc 181fef60ea09286270b178561764839b520e2e9c beowolx; cargo +stable build --release --locked; cp target/release/fast_1brc "$BIN/beowolx"; }
bsayed() { get bsayed/1brc 832d13a9c09ed8abc4adc313630f22ad71f6db6f bsayed; cargo +stable build --release --locked; cp target/release/onebrc "$BIN/bsayed"; }
superioone() { get SuperioOne/1brc 4789d7857e9867ce37dd2ab1a44eb7072e64b946 superioone; cargo +stable build --release --locked; cp target/release/challenge_1brc "$BIN/superioone"; }
lehuyduc() { get lehuyduc/1brc-simd 995e89ba84feeecdf1084bcde45a484461f25e7c lehuyduc; g++ -o "$BIN/lehuyduc" main.cpp -O3 -std=c++17 -march=native -m64 -lpthread -DN_THREADS_PARAM=$(nproc) -DN_CORES_PARAM=$(nproc) -g; }
graphicsman() { get graphicsMan/1brc 85f5c37a48213953e5dd43ab6d036da19cbf0463 graphicsman; "$CLANG" -std=c++23 -O3 -march=native CalculateAverage_graphicsMan.cpp -o "$BIN/graphicsman" -lstdc++ -lm -lpthread; }
noahfalk() { get noahfalk/1brc b1d1617661fe12c8b140ab8e950eebcceef677d2 noahfalk; dotnet publish -c release -r linux-x64 1brc/1brc.csproj -o "$SRC/noahfalk-out"; cp "$SRC/noahfalk-out/1brc" "$BIN/noahfalk"; }
rows_rust() { rustc --edition 2021 -C opt-level=3 -C target-cpu=native -C panic=abort -C codegen-units=1 -C relocation-model=static "$ROOT/rust/rows.rs" -o "$BIN/rows-rust"; }
davidhruby() { get davidhruby/brrr 850f7080cdd06fbbd1e5cf6710e67bcf6cd9d69c brrr; cargo build --release --bin david; cp target/release/david "$BIN/davidhruby"; }
austindonisan() { get austindonisan/1brc 139e41642e25fd0d90011ed84898f7ce2a3af05f austindonisan; "$CLANG" 1brc.c -std=c17 -march=native -mtune=native -Ofast -o "$BIN/austindonisan"; }
blood_official() {
  curl -fsSL --retry 3 -o "$SRC/blood.tgz" https://github.com/anomalyco/blood/releases/download/v0.0.26/blood-0.0.26-linux-x86_64.tar.gz
  echo "48d8559540831112ae35d5699db990eec5176566eee8e3ac29505fd34e62c1e6  $SRC/blood.tgz" | sha256sum -c
  mkdir -p "$SRC/blood-tc" && tar -xzf "$SRC/blood.tgz" -C "$SRC/blood-tc"
  get anomalyco/blood 87bb2d62f564a5ee3f1651244f6c8250bfc4014a blood "bench/1brc"
  rustc -C opt-level=3 -C lto=thin -C codegen-units=1 -C target-cpu=native -C panic=abort bench/1brc/rust_1brc.rs -o "$BIN/blood-ref-rust"
  # the package outside its workspace, with the compiler of the release
  mkdir -p "$SRC/blood-pkg" && cp bench/1brc/{blood_1brc,package}.blood "$SRC/blood-pkg/"
  cd "$SRC/blood-pkg"; blood build brc.main --release -o "$BIN/blood-official"
  BLOOD_CPU=native blood build brc.main --release -o "$BIN/blood-native"
}

# The Java programs, one after the other: each build takes all CPUs. Then the contest's two fastest entries with the same GraalVM, as their own scripts build them.
graalvm() {
  curl -fsSL --retry 3 -o "$SRC/graalvm.tgz" https://download.oracle.com/graalvm/25/archive/graalvm-jdk-25.0.4_linux-x64_bin.tar.gz
  echo "76007c309f821aaf435bce63162ea0395587fc77350801c81643fe7feea37276  $SRC/graalvm.tgz" | sha256sum -c
  mkdir -p "$SRC/graalvm" && tar -xzf "$SRC/graalvm.tgz" -C "$SRC/graalvm" --strip-components=1
  dpkg -s zlib1g-dev > /dev/null || sudo apt-get install -y -qq zlib1g-dev
}
rows_java_c() { GRAALVM_HOME="$SRC/graalvm" CC="$CLANG" sh "$ROOT/java/build.sh" "$BIN" with_c; }
rows_java() { GRAALVM_HOME="$SRC/graalvm" sh "$ROOT/java/build.sh" "$BIN" java_only; }
contest_java() { # entry, what is set up at build time
  local c=dev.morling.onebrc.CalculateAverage_$1
  get gunnarmorling/1brc db064194be375edc02d6dbcd21268ad40f7e2869 "contest-$1" "src/main/java/dev/morling/onebrc/CalculateAverage_$1.java"
  "$SRC/graalvm/bin/javac" -nowarn -d classes "src/main/java/dev/morling/onebrc/CalculateAverage_$1.java"
  "$SRC/graalvm/bin/native-image" -O3 -march=native -H:+UnlockExperimentalVMOptions -H:TuneInlinerExploration=1 --gc=epsilon -H:-GenLoopSafepoints \
    --initialize-at-build-time="$c$2" -cp classes -o "$BIN/$1" "$c"
}
java_all() {
  if [[ -n "${ONLY:-}" && ! "$ONLY" =~ java|thomaswue|artsiomkorzun ]]; then return; fi
  ( set -e; graalvm ) > "$LOG/graalvm.log" 2>&1 || { echo "FAILED graalvm"; tail -5 "$LOG/graalvm.log"; return; }
  one rows-java-c rows_java_c; one rows-java rows_java; one thomaswue contest_java thomaswue '$Scanner'; one artsiomkorzun contest_java artsiomkorzun ''
}

# TaH00R's five versions, as its build.sh builds them (x86-64-v3, Blood 0.0.26), and as "-native" with our compilers and flags
TAH="$SRC/tah"
tah_c() { "$CLANG" -O3 -march=x86-64-v3 -pthread "$TAH/c/main.c" -o "$BIN/tah-c"; }
tah_c_native() { "$CLANG" -O3 -march=native -fno-pie -no-pie "$TAH/c/main.c" -o "$BIN/tah-c-native" -lpthread; }
tah_rust() { RUSTFLAGS= rustc --edition 2024 -O -C target-cpu=x86-64-v3 "$TAH/rust/main.rs" -o "$BIN/tah-rust"; }
tah_rust_native() { rustc --edition 2024 -C opt-level=3 -C target-cpu=native -C panic=abort -C codegen-units=1 -C relocation-model=static "$TAH/rust/main.rs" -o "$BIN/tah-rust-native"; }
tah_zig() { "$SRC/zig-tc/zig" build-exe "$TAH/zig/main.zig" -O ReleaseFast -mcpu x86_64_v3 -fstrip -femit-bin="$BIN/tah-zig"; }
tah_zig_native() { "$SRC/zig-tc/zig" build-exe -O ReleaseFast -mcpu=native -fllvm -fstrip "$TAH/zig/main.zig" -femit-bin="$BIN/tah-zig-native"; }
tah_odin() { "$SRC/odin-tc/odin" build "$TAH/odin" -o:speed -microarch:x86-64-v3 -out:"$BIN/tah-odin"; }
tah_odin_native() { "$SRC/odin-tc/odin" build "$TAH/odin" -out:"$BIN/tah-odin-native" -o:speed -microarch:native -no-bounds-check -disable-assert -reloc-mode:static -extra-linker-flags:-no-pie; }
tah_blood() { mkdir -p "$SRC/tah-b26" && cp "$TAH"/blood/*.blood "$SRC/tah-b26/" && cd "$SRC/tah-b26"; "$SRC/blood-tc/blood" build bloodline.main --release -o "$BIN/tah-blood"; }
tah_blood_native() {
  export BLOOD_CC=$(command -v clang-20 || echo "$CLANG"); echo "with $BLOOD_CC"
  mkdir -p "$SRC/tah-b28" && cp "$TAH"/blood/*.blood "$SRC/tah-b28/" && cd "$SRC/tah-b28"
  BLOOD_CPU=native "$SRC/blood28-tc/blood" build bloodline.main --release -o "$BIN/tah-blood-native"
}
( get andrey-usa/compara-polyglot-experiments 5b92269403faa2a0433ebfb740c0d2f6378da5f6 before ) || echo "FAILED to fetch the earlier versions"
# always fetched: the last test of the workflow uses its generator
( get TaH00R/1brc-blood 01d94efd2cecad802a9ca444dcbf0107c07fb9f7 tah ) || echo "FAILED to fetch tah"

"$CLANG" --version | head -1; rustc --version
( one rows-c rows_c; one rows-c-before rows_c_before; one rows-c-pgo rows_c_pgo; one rows-cpp rows_cpp; one rows-cpp-gcc rows_cpp_gcc; one rows-rust rows_rust; one rows-rust-before before rows-rust-before rows_rust; one rows-rust-safe-before before rows-rust-safe-before rows_rust_safe rows-rust-safe-old native; one rows-rust-safe rows_rust_safe rows-rust-safe native; one rows-rust-safe-v3 rows_rust_safe rows-rust-safe-v3 x86-64-v3
  one rows-rust-safe-unchecked rows_rust_safe rows-rust-safe-unchecked native 's/^const CHECK: bool = true/const CHECK: bool = false/'
  one rows-rust-safe-off16 rows_rust_safe rows-rust-safe-off16 native 's/align_offset(PAGE);/align_offset(PAGE) + 16;/;s/vec!.0u8; PAGE + SPAN/vec![0u8; 2 * PAGE + SPAN/'
  one austindonisan austindonisan; one tah-c tah_c; one tah-c-native tah_c_native; one tah-rust tah_rust; one tah-rust-native tah_rust_native ) &
( one blood-official blood_official; one tah-blood tah_blood; one lehuyduc lehuyduc; one graphicsman graphicsman ) &
( one davidhruby davidhruby; one beowolx beowolx; one superioone superioone; one bsayed bsayed ) &
( one noahfalk noahfalk ) &
java_all &
( one rows-zig zig rows-zig ReleaseFast; one rows-zig-checked zig rows-zig-checked ReleaseSafe; one rows-zig-before before rows-zig-before zig rows-zig ReleaseFast; one tah-zig tah_zig; one tah-zig-native tah_zig_native ) &
( one rows-odin odin; one rows-odin-checked rows_odin rows-odin-checked; one rows-odin-before before rows-odin-before rows_odin rows-odin -no-bounds-check -disable-assert; clang20 > "$LOG/clang20.log" 2>&1 || echo "no clang-20"; one rows-blood rows_blood
  one rows-blood-safe-before before rows-blood-safe-before rows_blood_safe rows-blood-safe-old native
  one rows-blood-safe-a blood_part a
  one rows-blood-safe-d blood_part d
  one rows-blood-safe-f blood_part f
  one rows-blood-safe rows_blood_safe rows-blood-safe native; one rows-blood-safe-v3 rows_blood_safe rows-blood-safe-v3 x86-64-v3
  one rows-blood-safe-unchecked rows_blood_safe rows-blood-safe-unchecked native 's/^priv const CHECK: bool = true/priv const CHECK: bool = false/'
  # one way to the file only, and copied to an address 16 bytes into a page
  one rows-blood-safe-mapped rows_blood_safe rows-blood-safe-mapped native 's/^priv const WAY: u32 = 0/priv const WAY: u32 = 1/'
  one rows-blood-safe-ahead rows_blood_safe rows-blood-safe-ahead native 's/^priv const WAY: u32 = 0/priv const WAY: u32 = 2/'
  one rows-blood-safe-copied rows_blood_safe rows-blood-safe-copied native 's/^priv const WAY: u32 = 0/priv const WAY: u32 = 3/'
  one rows-blood-safe-off16 rows_blood_safe rows-blood-safe-off16 native 's/^priv const WAY: u32 = 0/priv const WAY: u32 = 3/;s/^priv const TO_PAGE: u64 = PAGE - 16/priv const TO_PAGE: u64 = 0/'
  one rows-blood-before before rows-blood-before blood28 "$SRC/before/blood" rows-blood-old; one tah-odin tah_odin; one tah-odin-native tah_odin_native; one tah-blood-native tah_blood_native ) &
wait
ls "$BIN"
