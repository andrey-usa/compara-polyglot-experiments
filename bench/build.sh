#!/usr/bin/env bash
# Fetches every program at a fixed commit and builds it for this CPU into $BIN.
# usage: build.sh SRC BIN   (runs the builds side by side; a failed one is reported and left out)
set -uo pipefail
SRC=$(realpath -m "$1") BIN=$(realpath -m "$2") LOG=$(realpath -m "$1")/logs
mkdir -p "$SRC" "$BIN" "$LOG"
CLANG=$(command -v clang-17 || command -v clang-18 || command -v clang)
export PATH="$SRC/blood-tc:$PATH"

get() { # repo commit dir [sparse path]
  git init -q "$SRC/$3" && cd "$SRC/$3" && git remote add origin "https://github.com/$1" || return 1
  if [ -n "${4:-}" ]; then git sparse-checkout set --no-cone $4; fi
  for i in 1 2 3; do git fetch -q --depth 1 ${4:+--filter=blob:none} origin "$2" && break; sleep 5; done
  git checkout -q FETCH_HEAD
}
one() { # `set -e` has no effect inside a && or || list, so the status is read apart
  local n=$1 rc; shift
  ( set -e; "$@" ) > "$LOG/$n.log" 2>&1; rc=$?
  if [ $rc -eq 0 ]; then echo "built  $n"; else echo "FAILED $n"; tail -5 "$LOG/$n.log"; fi
}

austindonisan() { get austindonisan/1brc 139e41642e25fd0d90011ed84898f7ce2a3af05f austindonisan; "$CLANG" 1brc.c -std=c17 -march=native -mtune=native -Ofast -o "$BIN/austindonisan"; }
blood_official() {
  curl -fsSL --retry 3 -o "$SRC/blood.tgz" https://github.com/anomalyco/blood/releases/download/v0.0.26/blood-0.0.26-linux-x86_64.tar.gz
  echo "48d8559540831112ae35d5699db990eec5176566eee8e3ac29505fd34e62c1e6  $SRC/blood.tgz" | sha256sum -c
  mkdir -p "$SRC/blood-tc" && tar -xzf "$SRC/blood.tgz" -C "$SRC/blood-tc"
  get anomalyco/blood 87bb2d62f564a5ee3f1651244f6c8250bfc4014a blood "bench/1brc"
  # the package outside its workspace, with the compiler of the release
  mkdir -p "$SRC/blood-pkg" && cp bench/1brc/{blood_1brc,package}.blood "$SRC/blood-pkg/"
  cd "$SRC/blood-pkg"; blood build brc.main --release -o "$BIN/blood-official"
}

"$CLANG" --version | head -1; rustc --version
( one blood-official blood_official ) &
( one austindonisan austindonisan ) &
wait
ls "$BIN"
