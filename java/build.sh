#!/bin/sh
# build.sh OUT-DIR [with_c|java_only]: the two Java programs as native images. Needs GRAALVM_HOME (25 or later) and, for the one with C, clang.
#   rows-java-c  RowsC.java: threads, merging and printing in Java, the tables read with Unsafe, the hot loop in C
#   rows-java    Rows.java: Java only, without Unsafe (Vector API, memory segments)
set -eu
cd "$(dirname "$0")"
out=$1 cpu=${MARCH:-native} work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

with_c() {
  "${CC:-clang}" -O3 -march="$cpu" -c scan.c -o "$work/scan.o"
  ar rcs "$work/libscan.a" "$work/scan.o"
  "$GRAALVM_HOME/bin/javac" -nowarn -d "$work/c" RowsC.java Stations.java
  "$GRAALVM_HOME/bin/native-image" -O3 -march="$cpu" --gc=epsilon -J--sun-misc-unsafe-memory-access=allow \
    -H:+UnlockExperimentalVMOptions "-H:CLibraryPath=$work" -cp "$work/c" RowsC -o "$out/rows-java-c"
}

# The hot loop has to become one piece of machine code: a vector that is handed to a method that is still called becomes an object.
# So its small helpers and the library's are inlined whatever their size, and what is rarely needed never is.
java_only() {
  inline=$(printf 'Rows.%s,' getLong setLong getInt setInt getByte ends load store keep xor isZero hash value add words longs values storeValues zeros)
  inline="$inline$(printf '%s,' 'jdk.incubator.vector.*.*' 'jdk.internal.vm.vector.*.*' 'jdk.internal.misc.ScopedMemoryAccess.*' \
    'jdk.internal.foreign.AbstractMemorySegmentImpl.*' 'jdk.internal.foreign.NativeMemorySegmentImpl.*' \
    'java.lang.invoke.VarHandleSegment*.*' 'java.lang.invoke.VarHandleGuards.*')java.lang.invoke.VarHandle.*"
  "$GRAALVM_HOME/bin/javac" -nowarn --add-modules jdk.incubator.vector -d "$work/java" Rows.java Stations.java
  cp -r META-INF "$work/java/"
  "$GRAALVM_HOME/bin/native-image" -O3 -march="$cpu" --gc=epsilon --add-modules jdk.incubator.vector --enable-native-access=ALL-UNNAMED \
    --initialize-at-build-time=Rows,Stations -H:+UnlockExperimentalVMOptions -H:+VectorAPISupport -H:-GenLoopSafepoints \
    -H:NeverInline=Rows.run,Rows.longRows,Rows.addSlowly,Rows.oneRow,Rows.find,Rows.grow "-H:PriorityForceInline=$inline" \
    -H:TypicalGraphSize=100000 -H:TypicalGraphSizeMax=300000 -H:InlinedCompilerNodeLimit=1000000 -H:CallGraphSizeLimit=100000 \
    -H:MaximumDesiredSize=300000 -H:LimitInlinedInvokes=1000 -cp "$work/java" Rows -o "$out/rows-java"
}

for p in ${2:-with_c java_only}; do "$p"; done
