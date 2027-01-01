import static java.lang.foreign.ValueLayout.JAVA_BYTE;
import static java.lang.foreign.ValueLayout.JAVA_INT;
import static java.lang.foreign.ValueLayout.JAVA_LONG;
import static java.nio.ByteOrder.LITTLE_ENDIAN;

import java.io.IOException;
import java.lang.foreign.Arena;
import java.lang.foreign.FunctionDescriptor;
import java.lang.foreign.Linker;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.lang.invoke.VarHandle;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.concurrent.atomic.AtomicLong;
import jdk.incubator.vector.ByteVector;
import jdk.incubator.vector.LongVector;
import jdk.incubator.vector.VectorOperators;
import jdk.incubator.vector.VectorShuffle;
import jdk.incubator.vector.VectorSpecies;

/**
 * One Billion Row Challenge in Java without Unsafe: the Vector API and memory segments. Usage: rows-java FILE.
 * The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
 *
 * <p>Four cursors ("lanes") walk through four pieces of the input, and every round takes two rows from each, so that the processor always has
 * something to do while a value is on its way; the eight temperatures are worked out at once. There are two ways to get at the file, and every thread
 * tries both and keeps the faster: copying it into a small buffer, or mapping it.
 */
public final class Rows {
  private static final int LANES = 4;
  private static final int SPARE = 4; // times 32 bytes: more than the longest row
  private static final int VALUES = 256, PLACES = 320; // of a round, after its keys
  private static final int SMALL = 17, LARGE = 20; // log2 of the slots: at first, and once there are more than
  private static final int MANY = 1500; // so many names: fewer clashes
  private static final int LONGS = 1 << 14, LONG_SIZE = 160, MAX_NAMES = 40000;
  private static final long UNIT = 8 << 20; // what a thread takes from the file at a time,
  private static final int WINDOW = 1 << 20; // and what it copies of that at a time
  private static final long PIECE = 70000; // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
  private static final int SUM_BITS = 36, BIAS = 1000; // keeps the sums above zero

  private static final VectorSpecies<Byte> V = ByteVector.SPECIES_256;
  private static final VectorSpecies<Long> L = LongVector.SPECIES_256;
  // Constants, because a shuffle that is made where it is used keeps GraalVM from using vector instructions in the whole method.
  private static final VectorShuffle<Long> SWAP = VectorShuffle.fromValues(L, 1, 0, 3, 2);
  private static final LongVector WORD1 = LongVector.fromArray(L, new long[] {-1, 0, 0, 0}, 0), WORD2 = LongVector.fromArray(L, new long[] {0, -1, 0, 0}, 0);
  private static final LongVector WORD3 = LongVector.fromArray(L, new long[] {0, 0, -1, 0}, 0), WORD4 = LongVector.fromArray(L, new long[] {0, 0, 0, -1}, 0);
  // Fixed handles: a native image creates those behind MemorySegment.get at every call.
  private static final VarHandle LONG = ValueLayout.JAVA_LONG_UNALIGNED.withOrder(LITTLE_ENDIAN).varHandle().withInvokeExactBehavior();
  private static final VarHandle INT = ValueLayout.JAVA_INT_UNALIGNED.withOrder(LITTLE_ENDIAN).varHandle().withInvokeExactBehavior();
  private static final VarHandle BYTE = JAVA_BYTE.varHandle().withInvokeExactBehavior();
  /** The whole address space. */
  private static final MemorySegment M = MemorySegment.NULL.reinterpret(Long.MAX_VALUE);

  private static final long HUGE = 2 << 20;
  private static final FunctionDescriptor MMAP = FunctionDescriptor.of(JAVA_LONG, JAVA_LONG, JAVA_LONG, JAVA_INT, JAVA_INT, JAVA_INT, JAVA_LONG);
  private static final FunctionDescriptor MADVISE = FunctionDescriptor.of(JAVA_INT, JAVA_LONG, JAVA_LONG, JAVA_INT);
  private static final long ADDRESS = (1L << 47) - 1;

  private static FileChannel file;
  private static long size;
  private static final AtomicLong nextUnit = new AtomicLong();

  // A slot: the name (up to 32 bytes) or the stand-in of a longer one, then twice: long count << 36 | sum of (t + 1000), int lowest, int highest.
  // Lanes 0 and 2 use the first, 1 and 3 the second, so two rows of one station do not wait for each other.
  private long base = memory((64L << SMALL) + (long) LONGS * LONG_SIZE + 4096 + WINDOW + 4096);
  private int bits = SMALL, names, longNames;
  private final long longs = base + (64L << SMALL); // name[128], then its stand-in
  private final long keys = longs + (long) LONGS * LONG_SIZE; // the keys of a round, where they have to be in memory, its temperatures, and the ends of its rows
  private final long first = keys + 1024; // first + 128 - n keeps the first n of 128 bytes
  private long[] used = new long[MAX_NAMES];
  private final long[] count = new long[MAX_NAMES], sum = new long[MAX_NAMES];
  private final int[] min = new int[MAX_NAMES], max = new int[MAX_NAMES];
  private final long[] p = new long[LANES], end = new long[LANES];

  /** The operating system's own memory: zeroed when it is first touched, and on huge pages, for the table is large and read at random. */
  private static long memory(long bytes) {
    try {
      var linker = Linker.nativeLinker();
      var mmap = linker.downcallHandle(linker.defaultLookup().findOrThrow("mmap"), MMAP);
      var madvise = linker.downcallHandle(linker.defaultLookup().findOrThrow("madvise"), MADVISE);
      long m = (long) mmap.invokeExact(0L, bytes + HUGE, 3, 0x22, -1, 0L); // to read and write; private, no file
      if (m == -1) throw new OutOfMemoryError("mmap");
      m = m + HUGE - 1 & -HUGE;
      int ignored = (int) madvise.invokeExact(m, bytes, 14); // MADV_HUGEPAGE
      return m;
    } catch (Throwable e) {
      throw new IllegalStateException(e);
    }
  }

  private static long getLong(long p) {
    return (long) LONG.get(M, p);
  }

  private static void setLong(long p, long v) {
    LONG.set(M, p, v);
  }

  private static int getInt(long p) {
    return (int) INT.get(M, p);
  }

  private static void setInt(long p, int v) {
    INT.set(M, p, v);
  }

  private static byte getByte(long p) {
    return (byte) BYTE.get(M, p);
  }

  private static void setByte(long p, byte v) {
    BYTE.set(M, p, v);
  }

  private static ByteVector load(long p) {
    return ByteVector.fromMemorySegment(V, M, p, LITTLE_ENDIAN);
  }

  private static void store(ByteVector x, long p) {
    x.intoMemorySegment(M, p, LITTLE_ENDIAN);
  }

  /** A bit for the ';' of the row and one for its end, if they are among these 32 bytes. */
  private static long ends(ByteVector x, ByteVector newline, ByteVector semicolon) {
    return x.eq(newline).or(x.eq(semicolon)).toLong();
  }

  private static int zeros(long x) {
    return Long.numberOfTrailingZeros(x);
  }

  /** The first n bytes. 63 - n, without a subtraction. */
  private static ByteVector keep(ByteVector x, long first, long n) {
    return x.and(load(first + 65 + (n ^ 63)));
  }

  private static ByteVector xor(ByteVector a, ByteVector b) {
    return a.lanewise(VectorOperators.XOR, b);
  }

  private static boolean isZero(ByteVector x) {
    return x.reinterpretAsLongs().eq(0).allTrue();
  }

  /** The offset of the slot for a name whose first two words have this sum. */
  private static long hash(long words, int shift, long mask) {
    return words * 0x9E3779B97F4A7C15L >>> shift & mask;
  }

  private static long hash(ByteVector k, int shift, long mask) {
    var q = k.reinterpretAsLongs();
    return hash(q.lanewise(VectorOperators.XOR, q.rearrange(SWAP)).lane(0), shift, mask);
  }

  /** The temperature that starts at p, plus the bias, and a one for the count. */
  private static long value(long p) {
    long w = getLong(p), sign = (~w << 59) >> 63; // -1 for '-'
    int dot = zeros(~w & 0x10101000L);
    long digits = (w & ~(sign & 0xFF)) << (28 - dot) & 0x0F000F0F00L;
    long v = digits * 0x640A0001L >>> 32 & 0x3FF;
    return (v ^ sign) - sign + BIAS + (1L << SUM_BITS);
  }

  /** v: the temperature plus the bias, and a one for the count. */
  private static void add(long a, long v) {
    setLong(a, getLong(a) + v);
    int t = (int) v;
    if (t < getInt(a + 8)) setInt(a + 8, t);
    if (t > getInt(a + 12)) setInt(a + 12, t);
  }

  /** The last eight bytes before the line ends at a, b, c and d. Every load is placed so that they are already where they belong. */
  private static LongVector words(long a, long b, long c, long d) {
    return longs(a - 8).and(WORD1).or(longs(b - 16).and(WORD2)).or(longs(c - 24).and(WORD3).or(longs(d - 32).and(WORD4)));
  }

  private static LongVector longs(long p) {
    return LongVector.fromMemorySegment(L, M, p, LITTLE_ENDIAN);
  }

  /** The temperatures of the rows whose last eight bytes these are, plus the bias; those of a in the lower halves, those of b in the upper. */
  private static LongVector values(LongVector a, LongVector b) {
    // c0 = the byte before the last four, hi = c1 c2 '.' c4. c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
    var c0 = a.and(0xFFFFFFFFL).or(b.lanewise(VectorOperators.LSHL, 32)).reinterpretAsInts().lanewise(VectorOperators.LSHR, 24);
    var hi = a.lanewise(VectorOperators.LSHR, 32).or(b.and(0xFFFFFFFFL << 32)).reinterpretAsInts();
    var c1 = hi.and(0xFF);
    var minus = c1.eq('-');
    var none = c1.eq(';');
    var negative = minus.or(c0.eq('-').andNot(none));
    var digits = hi.and(0x0F000F0F).blend(hi.and(0x0F000F00), minus.or(none));
    var tens = digits.reinterpretAsShorts().mul((short) (10 << 8 | 1)).reinterpretAsInts().lanewise(VectorOperators.LSHR, 8).and(0xFF);
    var v = tens.reinterpretAsShorts().mul((short) 10).reinterpretAsInts().add(digits.lanewise(VectorOperators.LSHR, 24));
    return v.blend(v.neg(), negative).add(BIAS).reinterpretAsLongs();
  }

  /** Another place for a key whose first bytes many names share: from all of its bytes. */
  private static long elsewhere(long p, int n) {
    long h = 0;
    for (int i = 0; i < n; i += 8) {
      h = (h ^ getLong(p + i)) * 0x9E3779B97F4A7C15L;
      h ^= h >>> 32;
    }
    return h;
  }

  private static boolean same(long a, long b) {
    return ((getLong(a) ^ getLong(b)) | (getLong(a + 8) ^ getLong(b + 8)) | (getLong(a + 16) ^ getLong(b + 16)) | (getLong(a + 24) ^ getLong(b + 24))) == 0;
  }

  private static boolean free(long slot) {
    return (getLong(slot) | getLong(slot + 8) | getLong(slot + 16) | getLong(slot + 24)) == 0;
  }

  /** The offset of the slot of the key at k; a new key gets one. */
  private long find(long k) {
    long mask = ((1L << bits) - 1) << 6, h = hash(getLong(k) ^ getLong(k + 8), 58 - bits, mask);
    for (int tries = 1;; h = tries++ == 8 ? elsewhere(k, 32) & mask : h + 64 & mask) {
      long s = base + h;
      if (same(s, k)) return h;
      if (!free(s)) continue;
      if (names == MAX_NAMES) throw new IllegalStateException("too many names");
      M.asSlice(s, 32).copyFrom(M.asSlice(k, 32));
      clear(s);
      used[names] = h;
      min[names] = Integer.MAX_VALUE;
      max[names++] = Integer.MIN_VALUE;
      return h;
    }
  }

  private static void clear(long slot) {
    for (long a = slot + 32; a < slot + 64; a += 16) {
      setLong(a, 0);
      setInt(a + 8, Integer.MAX_VALUE);
      setInt(a + 12, Integer.MIN_VALUE);
    }
  }

  private void grow() {
    long old = base;
    var places = used;
    base = memory(64L << LARGE);
    bits = LARGE;
    used = new long[MAX_NAMES];
    int n = names;
    names = 0;
    var low = min.clone();
    var high = max.clone();
    for (int i = 0; i < n; i++) {
      long from = old + places[i], to = base + find(from);
      M.asSlice(to, 64).copyFrom(M.asSlice(from, 64));
    }
    System.arraycopy(low, 0, min, 0, n);
    System.arraycopy(high, 0, max, 0, n);
  }

  /** A row of more than 32 bytes. Writes the key that stands in for its name to `key`; returns the offset of its last byte. */
  private int longRow(long p, long key) {
    final long first = this.first & ADDRESS, longs = this.longs & ADDRESS;
    p &= ADDRESS;
    ByteVector newline = ByteVector.broadcast(V, '\n'), semicolon = ByteVector.broadcast(V, ';');
    ByteVector a = load(p), b = load(p + 32), c = load(p + 64), d = load(p + 96);
    long lo = ends(a, newline, semicolon) | ends(b, newline, semicolon) << 32, hi = ends(c, newline, semicolon) | ends(d, newline, semicolon) << 32;
    int n = lo != 0 ? zeros(lo) : 64 + zeros(hi), e = n + 3 + (zeros(~getLong(p + n + 1) & 0x10101000L) >>> 3);
    if (n <= 32) {
      store(keep(a, first, n), key);
      if (n < 32) return e;
    }
    long m = first + 128 - n;
    a = a.and(load(m));
    b = b.and(load(m + 32));
    c = c.and(load(m + 64));
    d = d.and(load(m + 96));
    long k = 0x9E3779B97F4A7C15L, hash = ((getLong(p) * k ^ getLong(p + 8)) * k ^ getLong(p + n - 8)) * k;
    int i = (int) (hash >>> 50);
    for (int tries = 1;; i = tries++ == 8 ? (int) elsewhereLong(p, n) & LONGS - 1 : i + 1 & LONGS - 1) {
      long s = longs + (long) i * LONG_SIZE;
      var x = xor(load(s), a).or(xor(load(s + 32), b)).or(xor(load(s + 64), c)).or(xor(load(s + 96), d));
      if (!isZero(x)) {
        if (getByte(s + 159) != 0) continue;
        newLong(p, n, s, hash, i);
      }
      store(load(s + 128), key);
      return e;
    }
  }

  private void newLong(long p, int n, long s, long hash, int i) {
    if (++longNames == LONGS) throw new IllegalStateException("too many names");
    M.asSlice(s, n).copyFrom(M.asSlice(p, n));
    setLong(s + 128, hash);
    setInt(s + 136, i);
    setByte(s + 159, (byte) 1);
  }

  private long elsewhereLong(long p, int n) {
    long h = 0;
    for (int i = 0; i < n; i += 8) {
      h = (h ^ getLong(p + i) & getLong(first + 128 - n + i)) * 0x9E3779B97F4A7C15L;
      h ^= h >>> 32;
    }
    return h;
  }

  /** One row. Returns the start of the next. */
  private long oneRow(long p) {
    int n = 0;
    while (getByte(p + n) != ';') n++;
    int e = n + 3 + (zeros(~getLong(p + n + 1) & 0x10101000L) >>> 3); // by the '.': the last row may lack its line end
    if (n < 32) {
      for (int i = 0; i < 32; i++) setByte(keys + i, i < n ? getByte(p + i) : 0);
    } else {
      longRow(p, keys);
    }
    add(base + find(keys) + 32, value(p + n + 1));
    return p + e + 1;
  }

  /** Those of four rows, from the keys and the temperatures at v: some of the names are not where their hashes say. */
  private void addSlowly(long v) {
    for (int i = 0; i < LANES; i++) add(base + find(keys + i * 32) + 32, getLong(v + i * 8));
  }

  private static void storeValues(LongVector a, LongVector b, long p) {
    var v = values(a, b);
    v.and(0xFFFFFFFFL).or(1L << SUM_BITS).intoMemorySegment(M, p, LITTLE_ENDIAN);
    v.lanewise(VectorOperators.LSHR, 32).or(1L << SUM_BITS).intoMemorySegment(M, p + 32, LITTLE_ENDIAN);
  }

  /**
   * Two rows per lane at a time, as long as no lane can come to its end: each has at least 32 * left bytes. Every lane is written out, for Java has no
   * macros, and an array or an object per lane would not stay in registers.
   *
   * <p>ADDRESS keeps an address as it is, and tells the compiler that it is in range: then it leaves out the checks. For the same reason p0 to p3 are 64
   * less than the places they stand for, so that nothing is ever read below them.
   */
  private void run(int left) {
    final long base = this.base & ADDRESS, first = this.first & ADDRESS, keys = this.keys & ADDRESS, mask = ((1L << bits) - 1) << 6 & (64L << LARGE) - 1;
    final int shift = 58 - bits;
    final ByteVector newline = ByteVector.broadcast(V, '\n'), semicolon = ByteVector.broadcast(V, ';');
    long p0 = p[0] - 64, p1 = p[1] - 64, p2 = p[2] - 64, p3 = p[3] - 64;
    while (left >= SPARE) {
      p0 &= ADDRESS;
      var r0 = load(p0 + 64);
      long m0 = ends(r0, newline, semicolon);
      var k0 = keep(r0, first, zeros(m0));
      int e0 = zeros(m0 & m0 - 1);
      p0 = p0 + e0 + 1;
      p1 &= ADDRESS;
      var r1 = load(p1 + 64);
      long m1 = ends(r1, newline, semicolon);
      var k1 = keep(r1, first, zeros(m1));
      int e1 = zeros(m1 & m1 - 1);
      p1 = p1 + e1 + 1;
      p2 &= ADDRESS;
      var r2 = load(p2 + 64);
      long m2 = ends(r2, newline, semicolon);
      var k2 = keep(r2, first, zeros(m2));
      int e2 = zeros(m2 & m2 - 1);
      p2 = p2 + e2 + 1;
      p3 &= ADDRESS;
      var r3 = load(p3 + 64);
      long m3 = ends(r3, newline, semicolon);
      var k3 = keep(r3, first, zeros(m3));
      int e3 = zeros(m3 & m3 - 1);
      p3 = p3 + e3 + 1;
      if ((e0 | e1 | e2 | e3) > 63) { // some row has more than 32 bytes
        store(k0, keys + 0 * 32);
        setLong(keys + PLACES + 0 * 8, p0);
        store(k1, keys + 1 * 32);
        setLong(keys + PLACES + 1 * 8, p1);
        store(k2, keys + 2 * 32);
        setLong(keys + PLACES + 2 * 8, p2);
        store(k3, keys + 3 * 32);
        setLong(keys + PLACES + 3 * 8, p3);
        left -= longRows(e0 >> 6 | e1 >> 6 << 1 | e2 >> 6 << 2 | e3 >> 6 << 3);
        k0 = load(keys + 0 * 32);
        p0 = getLong(keys + PLACES + 0 * 8) & ADDRESS;
        k1 = load(keys + 1 * 32);
        p1 = getLong(keys + PLACES + 1 * 8) & ADDRESS;
        k2 = load(keys + 2 * 32);
        p2 = getLong(keys + PLACES + 2 * 8) & ADDRESS;
        k3 = load(keys + 3 * 32);
        p3 = getLong(keys + PLACES + 3 * 8) & ADDRESS;
      }
      long a0 = base + hash(k0, shift, mask), a1 = base + hash(k1, shift, mask), a2 = base + hash(k2, shift, mask), a3 = base + hash(k3, shift, mask);
      var dA = xor(k0, load(a0)).or(xor(k1, load(a1))).or(xor(k2, load(a2))).or(xor(k3, load(a3)));
      var wA = words(p0 + 63, p1 + 63, p2 + 63, p3 + 63);
      left--;
      if (!isZero(dA)) { // some name is not where its hash says
        store(k0, keys + 0 * 32);
        store(k1, keys + 1 * 32);
        store(k2, keys + 2 * 32);
        store(k3, keys + 3 * 32);
        storeValues(wA, wA, keys + VALUES);
        addSlowly(keys + VALUES);
        continue;
      }
      p0 &= ADDRESS;
      var r4 = load(p0 + 64);
      long m4 = ends(r4, newline, semicolon);
      var k4 = keep(r4, first, zeros(m4));
      int e4 = zeros(m4 & m4 - 1);
      p0 = p0 + e4 + 1;
      p1 &= ADDRESS;
      var r5 = load(p1 + 64);
      long m5 = ends(r5, newline, semicolon);
      var k5 = keep(r5, first, zeros(m5));
      int e5 = zeros(m5 & m5 - 1);
      p1 = p1 + e5 + 1;
      p2 &= ADDRESS;
      var r6 = load(p2 + 64);
      long m6 = ends(r6, newline, semicolon);
      var k6 = keep(r6, first, zeros(m6));
      int e6 = zeros(m6 & m6 - 1);
      p2 = p2 + e6 + 1;
      p3 &= ADDRESS;
      var r7 = load(p3 + 64);
      long m7 = ends(r7, newline, semicolon);
      var k7 = keep(r7, first, zeros(m7));
      int e7 = zeros(m7 & m7 - 1);
      p3 = p3 + e7 + 1;
      if ((e4 | e5 | e6 | e7) > 63) { // some row has more than 32 bytes
        store(k4, keys + 0 * 32);
        setLong(keys + PLACES + 0 * 8, p0);
        store(k5, keys + 1 * 32);
        setLong(keys + PLACES + 1 * 8, p1);
        store(k6, keys + 2 * 32);
        setLong(keys + PLACES + 2 * 8, p2);
        store(k7, keys + 3 * 32);
        setLong(keys + PLACES + 3 * 8, p3);
        left -= longRows(e4 >> 6 | e5 >> 6 << 1 | e6 >> 6 << 2 | e7 >> 6 << 3);
        k4 = load(keys + 0 * 32);
        p0 = getLong(keys + PLACES + 0 * 8) & ADDRESS;
        k5 = load(keys + 1 * 32);
        p1 = getLong(keys + PLACES + 1 * 8) & ADDRESS;
        k6 = load(keys + 2 * 32);
        p2 = getLong(keys + PLACES + 2 * 8) & ADDRESS;
        k7 = load(keys + 3 * 32);
        p3 = getLong(keys + PLACES + 3 * 8) & ADDRESS;
      }
      long a4 = base + hash(k4, shift, mask), a5 = base + hash(k5, shift, mask), a6 = base + hash(k6, shift, mask), a7 = base + hash(k7, shift, mask);
      var dB = xor(k4, load(a4)).or(xor(k5, load(a5))).or(xor(k6, load(a6))).or(xor(k7, load(a7)));
      var wB = words(p0 + 63, p1 + 63, p2 + 63, p3 + 63);
      left--;
      storeValues(wA, wB, keys + VALUES);
      if (!isZero(dB)) {
        store(k4, keys + 0 * 32);
        store(k5, keys + 1 * 32);
        store(k6, keys + 2 * 32);
        store(k7, keys + 3 * 32);
        add(a0 + 32, getLong(keys + VALUES + 0));
        add(a1 + 48, getLong(keys + VALUES + 8));
        add(a2 + 32, getLong(keys + VALUES + 16));
        add(a3 + 48, getLong(keys + VALUES + 24));
        addSlowly(keys + VALUES + 32);
        continue;
      }
      add(a0 + 32, getLong(keys + VALUES + 0));
      add(a1 + 48, getLong(keys + VALUES + 8));
      add(a2 + 32, getLong(keys + VALUES + 16));
      add(a3 + 48, getLong(keys + VALUES + 24));
      add(a4 + 32, getLong(keys + VALUES + 32));
      add(a5 + 48, getLong(keys + VALUES + 40));
      add(a6 + 32, getLong(keys + VALUES + 48));
      add(a7 + 48, getLong(keys + VALUES + 56));
    }
    p[0] = p0 + 64;
    p[1] = p1 + 64;
    p[2] = p2 + 64;
    p[3] = p3 + 64;
  }

  /** Those of a round that have more than 32 bytes: a bit for each. Returns by how many rounds they shorten what is left. */
  private int longRows(int which) {
    int rounds = 0;
    for (; which != 0; which &= which - 1) {
      int i = Integer.numberOfTrailingZeros(which);
      long place = keys + PLACES + i * 8, start = getLong(place) - 65;
      int e = longRow(start + 64, keys + i * 32);
      setLong(place, start + e + 1);
      rounds += e >>> 5;
    }
    return rounds;
  }

  /** The first row that starts at p or later, or `to`: the last row may lack its line end. */
  private static long rowAfter(long p, long to) {
    for (p--; p < to; p++) if (getByte(p) == '\n') return p + 1;
    return to;
  }

  /** All rows that start in from..to. There is a line end before `from`, and there are 256 bytes after `to`. */
  private void scan(long from, long to) {
    long next = from;
    for (int i = 0; i < LANES; i++) p[i] = end[i] = to;
    for (;;) {
      long least = Long.MAX_VALUE;
      for (int i = 0; i < LANES; i++) {
        while (end[i] - p[i] < SPARE * 32) {
          while (p[i] < end[i]) p[i] = oneRow(p[i]);
          if (next < to) {
            p[i] = rowAfter(next, to);
            end[i] = next = to - next > PIECE + PIECE / 2 ? next + PIECE : to;
            continue;
          }
          int j = 0; // nothing new: take half of the longest lane
          for (int l = 1; l < LANES; l++) if (end[l] - p[l] > end[j] - p[j]) j = l;
          if (end[j] - p[j] < 1024) {
            for (int l = 0; l < LANES; l++) while (p[l] < end[l]) p[l] = oneRow(p[l]);
            return;
          }
          p[i] = rowAfter(p[j] + (end[j] - p[j]) / 2, end[j]);
          end[i] = end[j];
          end[j] = p[i];
        }
      }
      for (int i = 0; i < LANES; i++) least = Math.min(least, end[i] - p[i]);
      run((int) (least / 32));
      if (bits == SMALL && names > MANY) grow();
    }
  }

  /** Moves the sums to the totals, before a sum can run over. */
  private void flush() {
    for (int i = 0; i < names; i++) {
      long slot = base + used[i];
      for (long a = slot + 32; a < slot + 64; a += 16) {
        long s = getLong(a), n = s >>> SUM_BITS;
        if (n == 0) continue;
        count[i] += n;
        sum[i] += (s & (1L << SUM_BITS) - 1) - n * BIAS;
        min[i] = Math.min(min[i], getInt(a + 8) - BIAS);
        max[i] = Math.max(max[i], getInt(a + 12) - BIAS);
      }
      clear(slot);
    }
  }

  /** Rows of the file that start in from..to, mapped. */
  private void look(long from, long to) throws IOException {
    try (var arena = Arena.ofConfined()) {
      long m = file.map(FileChannel.MapMode.READ_ONLY, from - 64, to - from + 64 + 256, arena).address() + 64;
      scan(m, m + to - from);
    }
  }

  /** Rows of the file that start in from..to, read into a buffer that fits the cache. */
  private void copy(ByteBuffer b, long m, long from, long to) throws IOException {
    for (long next; from < to; from = next) {
      next = Math.min(from + WINDOW, to);
      int lead = from == 0 ? 0 : 64;
      b.clear().position(64 - lead).limit((int) (64 + next - from + 256));
      while (b.hasRemaining() && file.read(b, from - 64 + b.position()) > 0) {}
      while (b.hasRemaining()) b.put((byte) 0);
      scan(m + 64, m + 64 + next - from);
    }
  }

  /** Takes units of the file until none is left. */
  private Rows work() {
    long buffer = keys + 4096;
    var bytes = M.asSlice(buffer, WINDOW + 4096).asByteBuffer();
    setByte(buffer + 63, (byte) '\n');
    M.asSlice(first, 128).fill((byte) -1);
    long[] best = {Long.MAX_VALUE, Long.MAX_VALUE}; // shortest time for a unit: copied, mapped
    try {
      // The first unit fills the table and does not count, the next four are tried in turn.
      for (int tried = 0;; tried++) {
        long from = nextUnit.getAndAdd(UNIT), to = Math.min(from + UNIT, size);
        if (from >= size) break;
        int way = tried < 5 ? 1 - (tried & 1) : best[1] < best[0] ? 1 : 0;
        long start = System.nanoTime();
        if (way == 1 && from > 0 && to + 256 <= size) look(from, to);
        else copy(bytes, buffer, from, to);
        if (tried > 0 && tried < 5) best[way] = Math.min(best[way], System.nanoTime() - start);
        if ((tried & 15) == 15) flush();
      }
    } catch (IOException e) {
      throw new java.io.UncheckedIOException(e);
    }
    flush();
    return this;
  }

  private void addTo(Stations all) {
    for (int i = 0; i < names; i++) {
      long name = base + used[i];
      if (getByte(name + 31) != 0) name = longs + (long) getInt(name + 8) * LONG_SIZE;
      int n = 0;
      while (n < 128 && getByte(name + n) != 0) n++;
      all.add(new String(M.asSlice(name, n).toArray(JAVA_BYTE), StandardCharsets.UTF_8), count[i], sum[i], min[i], max[i]);
    }
  }

  public static void main(String[] args) throws Exception {
    if (args.length != 1) {
      System.err.println("usage: rows-java FILE");
      System.exit(2);
    }
    file = FileChannel.open(Path.of(args[0]));
    size = file.size();
    int n = Runtime.getRuntime().availableProcessors();
    var found = new Rows[n];
    var threads = new Thread[n];
    for (int i = 1; i < n; i++) {
      int own = i;
      threads[i] = new Thread(() -> found[own] = new Rows().work());
      threads[i].start();
    }
    found[0] = new Rows().work();
    var all = new Stations();
    for (int i = 0; i < n; i++) {
      if (i > 0) threads[i].join();
      found[i].addTo(all);
    }
    all.print();
    Runtime.getRuntime().halt(0); // leaves the memory to the kernel
  }
}
