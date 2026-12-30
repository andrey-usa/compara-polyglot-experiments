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
rows_c() { "$CLANG" -O3 -march=native "$ROOT/c/rows.c" -o "$BIN/rows-c" -lpthread; }
# the same programs, but the file is always mapped, a window at a time
rows_c_map() { sed 's/^  map = st.st_blksize >= HUGE;/  map = 1;/' "$ROOT/c/rows.c" > "$SRC/map.c"; grep -q '^  map = 1;' "$SRC/map.c"; "$CLANG" -O3 -march=native "$SRC/map.c" -o "$BIN/rows-c-map" -lpthread; }
rows_rust_map() { sed 's/let map = meta.blksize() >= HUGE;/let map = true;/' "$ROOT/rust/rows.rs" > "$SRC/map.rs"; grep -q 'let map = true;' "$SRC/map.rs"; rustc --edition 2021 -C opt-level=3 -C target-cpu=native -C panic=abort -C codegen-units=1 "$SRC/map.rs" -o "$BIN/rows-rust-map"; }
beowolx() { get beowolx/fast_1brc 181fef60ea09286270b178561764839b520e2e9c beowolx; cargo +stable build --release --locked; cp target/release/fast_1brc "$BIN/beowolx"; }
superioone() { get SuperioOne/1brc 4789d7857e9867ce37dd2ab1a44eb7072e64b946 superioone; cargo +stable build --release --locked; cp target/release/challenge_1brc "$BIN/superioone"; }
lehuyduc() { get lehuyduc/1brc-simd 995e89ba84feeecdf1084bcde45a484461f25e7c lehuyduc; g++ -o "$BIN/lehuyduc" main.cpp -O3 -std=c++17 -march=native -m64 -lpthread -DN_THREADS_PARAM=$(nproc) -DN_CORES_PARAM=$(nproc) -g; }
graphicsman() { get graphicsMan/1brc 85f5c37a48213953e5dd43ab6d036da19cbf0463 graphicsman; "$CLANG" -std=c++23 -O3 -march=native CalculateAverage_graphicsMan.cpp -o "$BIN/graphicsman" -lstdc++ -lm -lpthread; }
noahfalk() { get noahfalk/1brc b1d1617661fe12c8b140ab8e950eebcceef677d2 noahfalk; dotnet publish -c release -r linux-x64 1brc/1brc.csproj -o "$SRC/noahfalk-out"; cp "$SRC/noahfalk-out/1brc" "$BIN/noahfalk"; }
rows_rust() { rustc --edition 2021 -C opt-level=3 -C target-cpu=native -C panic=abort -C codegen-units=1 "$ROOT/rust/rows.rs" -o "$BIN/rows-rust"; }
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

"$CLANG" --version | head -1; rustc --version
( one rows-c rows_c; one rows-rust rows_rust; one rows-c-map rows_c_map; one rows-rust-map rows_rust_map; one austindonisan austindonisan ) &
( one blood-official blood_official; one lehuyduc lehuyduc; one graphicsman graphicsman ) &
( one davidhruby davidhruby; one beowolx beowolx; one superioone superioone ) &
( one noahfalk noahfalk ) &
wait
ls "$BIN"
