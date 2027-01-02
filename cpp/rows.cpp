// One Billion Row Challenge: lowest, mean and highest temperature of every station. The C++ twin of rows.c; the comments there say why things are as they are.
// usage: rows FILE
// build: clang++ -std=c++20 -O3 -march=native -fno-pie -no-pie -static-libstdc++ -static-libgcc rows.cpp -o rows -lpthread   (needs AVX2 and BMI; g++: -ffp-contract=off)
// The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
//
// What C does with macros is done with templates: one main loop for each way to the file and each kind of table, and each lane a step of its own.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <immintrin.h>
#include <limits>
#include <memory>
#include <numeric>
#include <sched.h>
#include <span>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#define INLINE [[gnu::always_inline]] inline
#define APART [[gnu::noinline]]
#define RARE [[gnu::noinline, gnu::cold]]

namespace {
using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i32 = int32_t;
using i64 = int64_t;
using V = __m256i;
using X = __m128i;
using Cursor = const u8 *;

constexpr u32 SMALL = 15, LARGE = 17; // log2 of the slots, and of more than
constexpr u32 MANY = 11000;           // so many names
constexpr u32 FEW = 600;              // up to so many, a good factor for the hash keeps them apart; more are moved in so many
constexpr u32 GROUPS = 4096;
constexpr u32 LONG_BITS = 16, LONGS = 1 << LONG_BITS;
constexpr u32 MAX_NAMES = 40000;
constexpr u32 PATIENCE = 500;      // so many rows may not be where their hash says before the table is arranged anew
constexpr u64 UNIT = 8 << 20;      // what a thread takes from the file at a time,
constexpr u64 WINDOW = 1 << 20;    // and what it copies of that at a time
constexpr u64 FLUSH = 2 * UNIT, FLUSH_MOVED = 128 << 20; // after so many bytes the sums are moved to the totals: 2 units have 2.8 million rows at most, half of them in each sum
constexpr int SUM_BITS = 36;
constexpr u64 HUGE = 2 << 20, PAGE = 4096;
constexpr int AHEAD = 384;         // how far to prefetch in a mapped file
constexpr i64 PIECE = 70000;       // what a lane gets at a time
constexpr i32 CALM = 256;          // after so many rounds without a surprise the quick loop is tried,
constexpr i32 QUICK = 1024;        // and it runs so many before its places in the file are kept
constexpr int ROW = 33;            // the most that a round takes of a lane, except for longer rows, which it counts
constexpr i32 BIAS = 1000;         // keeps the sums above zero
constexpr u32 FIRST_FACTOR = 0x9E3779B1;
constexpr u64 K = 0x9E3779B97F4A7C15;
constexpr int LANES = 8;

struct Acc {
  u64 sum = 0; // of (t + 1000) << 32 | (1000 - t), which gives the sum of t and the count: see flush. In a table with `moved`: count << 36 | sum of (t + 1000)
  i32 min = std::numeric_limits<i32>::max(), neg = min; // lowest of t + 1000 and of 1000 - t; with `moved` of -(t + 1000)
  void add(i32 t, bool moved) {
    const i32 x = BIAS + t, n = moved ? -x : BIAS - t;
    sum += moved ? static_cast<u64>(x) | 1ull << SUM_BITS : static_cast<u64>(x) << 32 | static_cast<u32>(n);
    min = std::min(min, x), neg = std::min(neg, n);
  }
};
struct alignas(64) Slot {
  u8 key[32]; // a name of up to 27 bytes, or the stand-in of a longer one
  Acc acc[2]; // lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second
};
struct Long {
  u8 name[128]; // with zeros after its end; all zeros: a free entry
};
struct Total {
  u64 n = 0;
  i64 sum = 0;
  i32 min = 9999, max = -9999;
  void operator+=(const Total &o) { n += o.n, sum += o.sum, min = std::min(min, o.min), max = std::max(max, o.max); }
  // Half up, as the Java baseline; in steps, so that no fused multiply-add changes a tie.
  i32 mean() const {
    double x = sum / 10.0 / n;
    x *= 10.0;
    double f = std::floor(x);
    return x - f >= 0.5 ? f + 1.0 : f;
  }
};

// The first SIZE bytes are ones: at FIRST<SIZE> + SIZE - n there is a mask for the first n.
template <int SIZE> struct alignas(64) Ones {
  u8 b[2 * SIZE];
  constexpr Ones() : b{} { std::fill(b, b + SIZE, 0xff); }
};
constinit const Ones<32> FIRST;
constinit const Ones<128> FIRST128;

// Has the value computed here, not where it is used: the compiler would let it wait in memory.
template <class T> INLINE void hold(T &x) {
  if constexpr (std::is_same_v<T, V>) asm("" : "+x"(x));
  else asm("" : "+r"(x));
}
[[noreturn]] RARE void fail(const char *why) {
  perror(why);
  _exit(1);
}
template <class T> INLINE T raw(const u8 *p) {
  T w;
  memcpy(&w, p, sizeof w);
  return w;
}
INLINE V load(const void *p) { return _mm256_loadu_si256(static_cast<const V *>(p)); }
INLINE bool none(V x) { return _mm256_testz_si256(x, x); }
INLINE bool same(V a, V b) { return none(_mm256_xor_si256(a, b)); }
INLINE V either(V a, V b) { return _mm256_or_si256(a, b); }

// Zeroed memory that starts at a multiple of 2 MB, `lead` bytes after the start of the mapping at least.
u8 *reserve(u64 n, u64 lead, bool huge) {
  void *m = mmap(nullptr, n + lead + HUGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (m == MAP_FAILED) fail("mmap");
  u8 *p = reinterpret_cast<u8 *>((reinterpret_cast<u64>(m) + lead + HUGE - 1) & -HUGE);
  if (huge) madvise(p, n, MADV_HUGEPAGE);
  return p;
}

// A bit for the ';' of the row and one for its end, if they are among these 32 bytes.
INLINE u32 ends(V x) {
  const V t = _mm256_broadcastsi128_si256(_mm_setr_epi8(1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\n', ';', 0, 0, 0, 0));
  return _mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(t, x), x));
}
INLINE V keep(V x, Cursor table, u32 n) {
  i64 z = -static_cast<i64>(n);
  hold(z);
  return _mm256_and_si256(x, load(table + z));
}
INLINE V first(V x, u32 n) { return keep(x, FIRST.b + 32, n); }
// The first 16 bytes of four names, folded into eight each.
INLINE V fold(V a, V c, V b, V d) {
  V x = _mm256_inserti128_si256(a, _mm256_castsi256_si128(b), 1), y = _mm256_inserti128_si256(c, _mm256_castsi256_si128(d), 1);
  return _mm256_xor_si256(_mm256_unpacklo_epi64(x, y), _mm256_unpackhi_epi64(x, y));
}
INLINE V quads(Cursor a, Cursor c, Cursor b, Cursor d) {
  auto pair = [](Cursor lo, Cursor hi) { return _mm_loadh_pd(_mm_load_sd(reinterpret_cast<const double *>(lo)), reinterpret_cast<const double *>(hi)); };
  return _mm256_castpd_si256(_mm256_insertf128_pd(_mm256_castpd128_pd256(pair(a, c)), pair(b, d), 1));
}
// The eight bytes before the '\n' of four rows, given the starts of the next rows: a c b d.
INLINE V ends_of(Cursor a, Cursor b, Cursor c, Cursor d) {
  auto two = [](Cursor a, Cursor b) __attribute__((always_inline)) {
    auto before = [](Cursor q) __attribute__((always_inline)) { return _mm_loadu_si128(reinterpret_cast<const X *>(q - 17)); };
    return _mm256_inserti128_si256(_mm256_castsi128_si256(before(a)), before(b), 1);
  };
  return _mm256_unpackhi_epi64(two(a, b), two(c, d));
}
template <int I> INLINE V dwords(V a, V b) { return _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), I)); }
constexpr int at(int lane) { return (lane & 1) * 4 + (lane >> 1); } // where a lane stands in the vectors: 0 2 4 6 1 3 5 7

// f(0), f(1), ... with the number as a constant
template <int N, class F> INLINE void each(F &&f) {
  [&]<int... I>(std::integer_sequence<int, I...>) __attribute__((always_inline)) { (f(std::integral_constant<int, I>{}), ...); }(std::make_integer_sequence<int, N>{});
}

template <class... Words> u64 mix(Words... w) {
  u64 h = 0;
  ((h = (h ^ w) * K, h ^= h >> 32), ...);
  return h;
}
INLINE u32 folded(V k) {
  X q = _mm256_castsi256_si128(k);
  u64 w = _mm_cvtsi128_si64(q) ^ _mm_extract_epi64(q, 1);
  return static_cast<u32>(w) ^ static_cast<u32>(w >> 32) << 5;
}
INLINE u32 group(u32 x) { return (x ^ x >> 15) & (GROUPS - 1); }

struct Row {
  std::string_view name;
  Total total;
};

class Table {
  u8 *base;
  Long *longs;
  u32 nlong = 0, bits = SMALL, factor = FIRST_FACTOR, clashes = 0, patience = PATIENCE;
  i32 wait = CALM, waits = CALM; // rounds to go without a surprise before the quick loop is tried again
  bool wide = false;             // a name of 27 bytes is known, for which it can't be used
  bool moved = false;
  alignas(64) std::array<u32, GROUPS> move; // what is added to the slots of each group of names (by exclusive or), if `moved`
  std::vector<u32> used;
  std::vector<Total> totals;
  Cursor p[LANES], end[LANES];

  Slot &slot(u32 offset) { return *reinterpret_cast<Slot *>(base + offset); }
  u32 mask() const { return ((1u << bits) - 1) << 6; }

  // The offset of the slot of this key; a new key gets one.
  APART u32 find(V k) {
    u32 x = folded(k) * factor, h = x >> (26 - bits) & mask();
    if (moved) h ^= move[group(x)];
    for (int tries = 1;; tries++) {
      Slot &s = slot(h);
      V key = load(s.key);
      if (same(key, k)) return h;
      if (none(key)) {
        if (used.size() == MAX_NAMES) fail("too many names");
        memcpy(s.key, &k, 32);
        s.acc[0] = s.acc[1] = {};
        if (!s.key[31] && s.key[26]) wide = true;
        used.push_back(h), totals.emplace_back();
        return h;
      }
      if (tries != 8) h = (h + 64) & mask();
      else { // many names share the first 16 bytes: another place, from all of them
        alignas(32) u64 w[4];
        memcpy(w, &k, 32);
        h = mix(w[0], w[1], w[2], w[3]) & mask();
      }
    }
  }
  // The factor that puts the fewest of these names in the slot of another.
  u32 best_factor(std::span<const Slot> names) const {
    std::vector<u8> taken(1u << bits);
    u32 best = FIRST_FACTOR, least = ~0u, f = FIRST_FACTOR;
    for (int tries = 0; tries < 100 && least; tries++, f = f * 0x915F77F5u | 1) {
      std::fill(taken.begin(), taken.end(), 0);
      u32 n = 0;
      for (const Slot &s : names) n += taken[folded(load(s.key)) * f >> (32 - bits)]++ > 0;
      if (n < least) least = n, best = f;
    }
    return best;
  }
  // For each group of names, how far to move its slots so that no two names share one: first the large groups, while there is room.
  void best_moves(std::span<const Slot> names) {
    move.fill(0);
    std::vector<u32> start(GROUPS + 2), home(names.size());
    std::vector<u8> taken(1u << bits);
    // the groups one after the other: counted, then filled
    auto hashes = [&](auto &&f) { for (const Slot &s : names) f(folded(load(s.key)) * factor); };
    hashes([&](u32 x) { start[group(x) + 2]++; });
    const u32 largest = std::min(32u, *std::max_element(start.begin(), start.end()));
    std::partial_sum(start.begin(), start.end(), start.begin());
    hashes([&](u32 x) { home[start[group(x) + 1]++] = x >> (32 - bits); });
    for (u32 size = largest; size; size--)
      for (u32 g = 0; g < GROUPS; g++) {
        const std::span<const u32> slots(home.data() + start[g], start[g + 1] - start[g]);
        if (size < 32 ? slots.size() != size : slots.size() < size) continue;
        u32 best = 0, least = ~0u;
        for (u32 m = 0, tries = 0; tries < 256 && least; tries++, m = (m + 0x2F35) & ((1u << bits) - 1)) {
          u32 n = 0;
          for (u32 h : slots) n += taken[h ^ m];
          if (n < least) least = n, best = m;
        }
        for (u32 h : slots) taken[h ^ best] = 1;
        move[g] = best << 6;
      }
  }
  // Gives the names known by now places without clashes: a name that isn't where its hash says costs far more than another.
  RARE void arrange() {
    flush(); // `moved` changes the form of the sums
    std::vector<Slot> old;
    old.reserve(used.size());
    for (u32 h : used) old.push_back(slot(h)), memset(&slot(h), 0, sizeof(Slot));
    std::vector<Total> before = std::exchange(totals, {});
    used.clear();
    totals.reserve(MAX_NAMES);
    bits = old.size() > MANY ? LARGE : SMALL;
    moved = old.size() > FEW;
    factor = moved ? FIRST_FACTOR : best_factor(old);
    if (moved) best_moves(old);
    for (const Slot &s : old) memcpy(slot(find(load(s.key))).acc, s.acc, sizeof s.acc);
    totals.swap(before); // find() numbers them as before
    totals.reserve(MAX_NAMES);
  }
  RARE void new_long(Long &s, Cursor q, u64 n) {
    if (++nlong == LONGS / 2) fail("too many names");
    memcpy(s.name, q, n);
  }
  struct Key {
    V key;
    u32 last; // the offset of the last byte of the row
  };
  // A row of more than 32 bytes, its first in r, with the key that stands in for its name.
  INLINE Key long_row(Cursor q, V r) {
    V v[4] = {r, load(q + 32), load(q + 64), load(q + 96)};
    u64 lo = ends(v[0]) | static_cast<u64>(ends(v[1])) << 32, hi = ends(v[2]) | static_cast<u64>(ends(v[3])) << 32;
    u64 n = _tzcnt_u64(lo) + (_tzcnt_u64(hi) & -static_cast<u64>(!lo));
    u32 last = n + 3 + (_tzcnt_u32(~raw<u32>(q + n + 1) & 0x10101000) >> 3);
    Cursor m = FIRST128.b + 128 - n;
    each<4>([&](auto i) { v[i] = _mm256_and_si256(v[i], load(m + 32 * i)); });
    u64 hash = ((raw<u64>(q) * K ^ raw<u64>(q + 8)) * K ^ raw<u64>(q + n - 8)) * K;
    u32 i = hash >> (64 - LONG_BITS);
    for (int tries = 1;; tries++) {
      Long &s = longs[i];
      // the second half is looked at only for a name that has one
#ifdef __clang__
      Cursor rest = __builtin_unpredictable(n < 64) ? FIRST128.b + 128 : s.name + 64;
#else
      Cursor rest = n < 64 ? FIRST128.b + 128 : s.name + 64;
#endif
      hold(rest);
      V x = either(_mm256_xor_si256(load(s.name), v[0]), _mm256_xor_si256(load(s.name + 32), v[1]));
      V y = either(_mm256_xor_si256(load(rest), v[2]), _mm256_xor_si256(load(rest + 32), v[3]));
      if (!none(either(x, y))) [[unlikely]] {
        if (raw<u64>(s.name)) {
          if (tries != 8) i = (i + 1) & (LONGS - 1);
          else {
            u64 w[16];
            memcpy(w, v, 128);
            i = [&]<size_t... J>(std::index_sequence<J...>) { return mix(w[J]...); }(std::make_index_sequence<16>{}) & (LONGS - 1);
          }
          continue;
        }
        new_long(s, q, n);
      }
      return {_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_insert_epi32(_mm_cvtsi64_si128(hash), i, 2)), _mm_insert_epi8(_mm_setzero_si128(), 1, 15), 1), last};
    }
  }
  APART Key key_at(Cursor q) {
    V r = load(q);
    u32 m = ends(r), last = _tzcnt_u32(m & (m - 1));
    return last == 32 ? long_row(q, r) : Key{first(r, _tzcnt_u32(m)), last};
  }
  // One row, without the vectors. Returns the start of the next.
  APART Cursor one_row(Cursor q) {
    Key k = key_at(q);
    Slot &s = slot(find(k.key));
    q += k.last;
    i32 v = (q[-3] - '0') * 10 + q[-1] - '0';
    bool negative = q[-4] == '-';
    if (!negative && q[-4] != ';') v += (q[-4] - '0') * 100, negative = q[-5] == '-';
    s.acc[0].add(negative ? -v : v, moved);
    return q + 1;
  }
  static Cursor row_before(Cursor q) { // the start of the row that ends before q
    for (q--;; q -= 32)
      if (u32 m = _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(q - 32), _mm256_set1_epi8('\n')))) return q - _lzcnt_u32(m);
  }
  // Some name of the round is not where its hash says. The rows are `back` rows before q.
  APART void lookup(std::array<Cursor, LANES> q, int back, u32 *off) {
    clashes++;
    for (int i = 0; i < LANES; i++) {
      for (int j = 0; j < back; j++) q[i] = row_before(q[i]);
      V r = load(q[i]);
      u32 m = ends(r);
      bool is_long = !(m & (m - 1));
      V k = first(r, _tzcnt_u32(m));
      if (is_long || !same(k, load(slot(off[at(i)]).key))) off[at(i)] = find(is_long ? key_at(q[i]).key : k);
    }
  }

  // Rounds of eight rows, one per lane; every lane has at least ROW * rounds bytes left. The quick loop returns how many were done.
  // IS_QUICK: without a branch for long rows. With a name of up to 26 bytes the end of the row is among the first 33, so if it isn't among the 32 it is
  // the next. A longer name leads anywhere, but is in no slot while `wide` isn't set; on a name that isn't in its slot the quick loop ends.
  template <bool FETCH, bool MOVED, bool IS_QUICK> APART i32 rounds_of_eight(const i32 todo) {
    i32 rounds = todo;
    u8 *const base = this->base;
    const u32 *const move = this->move.data();
    alignas(32) u32 off[LANES], groups[LANES];
    Cursor q[LANES];
    V k[LANES], x, d;
    each<LANES>([&](auto i) __attribute__((always_inline)) { q[i] = p[i]; });
    const Cursor table = FIRST.b + 32;
    const V factor = _mm256_set1_epi32(this->factor), shift = _mm256_set1_epi32(26 - bits), mask = _mm256_set1_epi32(this->mask());
    auto offset = [&](int i) __attribute__((always_inline)) { return *static_cast<volatile u32 *>(&off[at(i)]); };
    auto cursors = [&]() __attribute__((always_inline)) { return std::array<Cursor, LANES>{q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]}; };

    // Find the ends of the name and of the row of a lane, keep the name, go to the next row.
    auto split = [&](auto i) __attribute__((always_inline)) {
      if (FETCH) _mm_prefetch(reinterpret_cast<const char *>(q[i] + AHEAD), _MM_HINT_T0);
      V r = load(q[i]);
      u32 m = ends(r), m2 = m & (m - 1);
      if (!IS_QUICK && !m2) [[unlikely]] {
        Key l = long_row(q[i], r);
        k[i] = l.key;
        rounds -= l.last >> 5;
        q[i] += static_cast<u64>(l.last) + 1;
        hold(q[i]);
      } else {
        k[i] = keep(r, table, _tzcnt_u32(m));
        if (IS_QUICK) hold(k[i]); // else it is put off, past the way out
        q[i] += static_cast<u64>(_tzcnt_u32(m2)) + 1;
        hold(q[i]);
      }
    };
    auto differs = [&](auto i) __attribute__((always_inline)) { return _mm256_xor_si256(k[i], _mm256_load_si256(reinterpret_cast<V *>(base + offset(i)))); };
    auto compare = [&](auto i) __attribute__((always_inline)) {
      d = either(d, differs(i));
      hold(d);
    };
    auto add2 = [&](V v, int i) __attribute__((always_inline)) { // to the accumulators of lanes i and i + 1
      X *a = reinterpret_cast<X *>(base + 32 + offset(i)), *b = reinterpret_cast<X *>(base + 48 + offset(i + 1));
      V old = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_load_si128(a)), _mm_load_si128(b), 1);
      V sum = _mm256_blend_epi32(_mm256_add_epi64(old, v), _mm256_min_epi32(old, v), 0xcc);
      hold(sum);
      _mm_store_si128(a, _mm256_castsi256_si128(sum));
      _mm_store_si128(b, _mm256_extracti128_si256(sum, 1));
    };
    auto add = [&]() __attribute__((always_inline)) {
      if constexpr (MOVED) {
        const V one = _mm256_set1_epi32(1 << (SUM_BITS - 32)), neg = _mm256_sub_epi32(_mm256_setzero_si256(), x);
        V s1 = _mm256_unpacklo_epi32(x, one), s2 = _mm256_unpackhi_epi32(x, one), m1 = _mm256_unpacklo_epi32(x, neg), m2 = _mm256_unpackhi_epi32(x, neg);
        add2(_mm256_unpacklo_epi64(s1, m1), 0);
        add2(_mm256_unpackhi_epi64(s1, m1), 2);
        add2(_mm256_unpacklo_epi64(s2, m2), 4);
        add2(_mm256_unpackhi_epi64(s2, m2), 6);
      } else {
        V neg = _mm256_sub_epi32(_mm256_set1_epi32(BIAS), x);
        x = _mm256_add_epi32(x, _mm256_set1_epi32(BIAS));
        V low = _mm256_unpacklo_epi32(x, neg);
        hold(low); // else the compiler runs out of registers
        add2(_mm256_shuffle_epi32(low, 0x41), 0);
        add2(_mm256_shuffle_epi32(low, 0xeb), 2);
        V high = _mm256_unpackhi_epi32(x, neg);
        add2(_mm256_shuffle_epi32(high, 0x41), 4);
        add2(_mm256_shuffle_epi32(high, 0xeb), 6);
      }
    };

    each<LANES>(split);
    for (;;) {
      // the hash of the names, as the offsets of their slots
      V a = fold(k[0], k[2], k[1], k[3]), b = fold(k[4], k[6], k[5], k[7]);
      V h = _mm256_xor_si256(dwords<0x88>(a, b), _mm256_slli_epi32(dwords<0xdd>(a, b), 5));
      h = _mm256_mullo_epi32(h, factor);
      const V g = _mm256_and_si256(_mm256_xor_si256(h, _mm256_srli_epi32(h, 15)), _mm256_set1_epi32(GROUPS - 1)); // as in group()
      _mm256_store_si256(reinterpret_cast<V *>(off), _mm256_and_si256(_mm256_srlv_epi32(h, shift), mask));
      if constexpr (MOVED) {
        _mm256_store_si256(reinterpret_cast<V *>(groups), g);
        asm("" : "+m"(off), "+m"(groups));
        each<LANES>([&](auto i) __attribute__((always_inline)) {
          u32 o = move[groups[i]], &to = off[i];
          to ^= o;
          asm("" : "+m"(to)); // else the compiler makes a vector of the eight, which takes 4 to 6% longer with many names
        });
      }
      asm("" : "+m"(off));

      // The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
      // c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
      if (MOVED) a = quads(q[0] - 9, q[2] - 9, q[1] - 9, q[3] - 9), b = quads(q[4] - 9, q[6] - 9, q[5] - 9, q[7] - 9);
      else a = ends_of(q[0], q[1], q[2], q[3]), b = ends_of(q[4], q[5], q[6], q[7]); // better with the quick loop, worse with many names
      V lo = dwords<0x88>(a, b), hi = dwords<0xdd>(a, b);
      // the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
      V s = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, '-' ^ ';', 0, 0));
      s = _mm256_cmpeq_epi32(_mm256_xor_si256(_mm256_shuffle_epi8(s, hi), _mm256_srli_epi32(lo, 24)), _mm256_set1_epi32('-'));
      V v = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0));
      v = _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, hi), _mm256_set1_epi32(0x01000a64));
      x = _mm256_madd_epi16(v, either(s, _mm256_set1_epi16(1)));
      if (MOVED) x = _mm256_add_epi32(x, _mm256_set1_epi32(BIAS));

      d = differs(std::integral_constant<int, 0>{});
      if (--rounds <= 0) break;
      each<LANES>([&](auto i) __attribute__((always_inline)) { // the next rows are split while this round's names are compared
        split(i);
        if constexpr (i + 1 < LANES) compare(std::integral_constant<int, i + 1>{});
      });
      if (!none(d)) [[unlikely]] {
        if (IS_QUICK) return todo - 1 - rounds;
        lookup(cursors(), 2, off);
      }
      add();
    }
    each<LANES - 1>([&](auto i) __attribute__((always_inline)) { compare(std::integral_constant<int, i + 1>{}); });
    if (!none(d)) {
      if (IS_QUICK) return todo - 1;
      lookup(cursors(), 1, off);
    }
    add();
    each<LANES>([&](auto i) __attribute__((always_inline)) { p[i] = q[i]; });
    return IS_QUICK ? todo : 0; // else one more value to keep
  }
  static Cursor skip(Cursor q, i32 n) { // the start of the row that is n rows after the one at q
    for (; n; q += 32) {
      u32 m = _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(q), _mm256_set1_epi8('\n')));
      const i32 here = std::popcount(m);
      if (here < n) { n -= here; continue; }
      while (--n) m &= m - 1;
      return q + _tzcnt_u32(m) + 1;
    }
    return q;
  }
  // As many rounds as the lanes have bytes for, in the loop that suits.
  template <bool FETCH> void round_up(i64 least) {
    const bool quick = wait <= 0 && !wide && !moved;
    const i32 rounds = quick ? std::min<i64>(least / ROW, QUICK) : least / 32;
    const u32 before = clashes;
    const i32 done = quick ? rounds_of_eight<FETCH, false, true>(rounds) : moved ? rounds_of_eight<FETCH, true, false>(rounds) : rounds_of_eight<FETCH, false, false>(rounds);
    if (quick && done < rounds) { // the rows after those are for the other loop
      for (Cursor &q : p) q = skip(q, done);
      if (waits < 1 << 29) waits *= 2;
      wait = waits;
    } else if (!quick) wait = clashes == before ? wait - rounds : waits;
  }

public:
  Table() {
    u64 slots = sizeof(Slot) << LARGE;
    base = reserve(slots + sizeof(Long) * LONGS, 0, true);
    longs = reinterpret_cast<Long *>(base + slots);
    used.reserve(MAX_NAMES), totals.reserve(MAX_NAMES);
  }
  // All rows that start in from..to. There is a '\n' before `from`, and there are 256 bytes after `to`.
  template <bool FETCH> APART void scan(Cursor from, Cursor to) {
    Cursor next = from;
    auto row_after = [](Cursor q, Cursor to) { // the first row that starts at q or later, or `to`: the last row may lack its '\n'
      auto e = static_cast<Cursor>(memchr(q - 1, '\n', to - q + 1));
      return e ? e + 1 : to;
    };
    auto left = [&](int i) { return end[i] - p[i]; };
    auto finish = [&](int i) { while (p[i] < end[i]) p[i] = one_row(p[i]); };
    std::fill(p, p + LANES, to), std::fill(end, end + LANES, to);
    for (;;) {
      for (int i = 0; i < LANES; i++)
        while (left(i) < ROW) {
          finish(i);
          if (next < to) {
            p[i] = row_after(next, to);
            end[i] = next = to - next > PIECE + PIECE / 2 ? next + PIECE : to;
            continue;
          }
          // nothing new: take half of the longest lane
          int j = 0;
          for (int l = 1; l < LANES; l++) if (left(l) > left(j)) j = l;
          if (left(j) < 1024) {
            for (int l = 0; l < LANES; l++) finish(l);
            return;
          }
          p[i] = row_after(p[j] + left(j) / 2, end[j]);
          end[i] = end[j];
          end[j] = p[i];
        }
      i64 least = left(0);
      for (int i = 1; i < LANES; i++) least = std::min<i64>(least, left(i));
      round_up<FETCH>(least);
      if (clashes > patience) arrange(), clashes = 0, patience *= 2;
    }
  }
  u64 bytes_to_flush() const { return moved ? FLUSH_MOVED : FLUSH; }
  // Moves the sums to the totals, before one can run over. With n rows and x the sum of their t + 1000, a sum is x * 2^32 + 2000 * n - x:
  // divided by 2^32 - 1 that gives x, and 2000 * n as the rest, as long as both are smaller, for 2.1 million rows. That form takes fewer instructions, but
  // with many names it costs more to come by here so often: a table with `moved` has the count above the sum, good for a hundred million rows.
  void flush() {
    constexpr u64 D = std::numeric_limits<u32>::max();
    for (u32 i = 0; i < used.size(); i++)
      for (Acc &a : slot(used[i]).acc) {
        if (!a.sum) continue;
        i64 x = moved ? a.sum & ((1ull << SUM_BITS) - 1) : a.sum / D, n = moved ? a.sum >> SUM_BITS : a.sum % D / (2 * BIAS);
        totals[i] += Total{static_cast<u64>(n), x - n * BIAS, a.min - BIAS, (moved ? -BIAS : BIAS) - a.neg};
        a = {};
      }
  }
  void rows(std::vector<Row> &out) {
    for (u32 i = 0; i < used.size(); i++) {
      const u8 *name = slot(used[i]).key;
      if (name[31]) name = longs[raw<u32>(name + 8)].name;
      out.push_back({reinterpret_cast<const char *>(name), totals[i]});
    }
  }
};

class File {
  int fd;
  u64 size;
  bool huge_pages;
  alignas(64) std::atomic<u64> next = 0;

  // Rows that start in from..to, mapped at m, in place of the last ones.
  template <bool FETCH> void look(Table &t, u8 *m, u64 from, u64 to) const {
    u64 lead = !from ? 0 : huge_pages ? HUGE : PAGE, end = std::min(to + PAGE, size);
    if (mmap(m - lead, end - from + lead, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, from - lead) == MAP_FAILED) fail("mmap");
    // zeros after the end of the file, also where that is the end of a page
    if (end == size && mmap(m + ((end - from + PAGE - 1) & -PAGE), PAGE, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) fail("mmap");
    t.scan<FETCH>(m, m + (to - from));
  }
  // Rows that start in from..last, read into a buffer that fits the cache.
  void copy(Table &t, u8 *b, u64 from, u64 last) const {
    for (; from < last; from += WINDOW) {
      u64 to = std::min(from + WINDOW, last), lead = from ? 64 : 0, want = lead + to - from + 256, n = 0;
      for (i64 k; n < want && (k = pread(fd, b - lead + n, want - n, from - lead + n)); n += k)
        if (k < 0) fail("read");
      if (n < lead + to - from) fail("the file shrank");
      memset(b - lead + n, 0, want - n);
      t.scan<false>(b, b + (to - from));
    }
  }

public:
  explicit File(const char *path) : fd(open(path, O_RDONLY)) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) fail(path);
    size = st.st_size;
    huge_pages = static_cast<u64>(st.st_blksize) >= HUGE; // what a tmpfs with huge pages says
  }
  // Takes units of the file until none is left.
  void work(Table &t) {
    u8 *m = reserve(UNIT + HUGE, HUGE, false), *b = reserve(HUGE, 0, true) + PAGE;
    m[-1] = b[-1] = '\n';
    using Clock = std::chrono::steady_clock;
    Clock::duration best[2] = {Clock::duration::max(), Clock::duration::max()}; // shortest time for a unit, each way
    u64 done = 0;
    for (int tried = 0;; tried++) {
      u64 from = next.fetch_add(UNIT, std::memory_order_relaxed), to = std::min(from + UNIT, size);
      if (from >= size) break;
      // Two ways: mapped with prefetching, or copied. On huge pages mapping always wins, there the other way is without prefetching.
      // The first unit fills the table and does not count, the next four are tried in turn. It starts with mapping: then each timed one also frees the last.
      const bool fetch = tried < 5 ? !(tried & 1) : best[1] < best[0], timed = tried > 0 && tried < 5;
      auto start = timed ? Clock::now() : Clock::time_point{};
      if (fetch) look<true>(t, m, from, to);
      else if (huge_pages) look<false>(t, m, from, to);
      else copy(t, b, from, to);
      if (timed) best[fetch] = std::min(best[fetch], Clock::now() - start);
      if ((done += UNIT) >= t.bytes_to_flush()) t.flush(), done = 0;
    }
    t.flush();
  }
};

// By UTF-16 units, as Java orders strings: what UTF-8 starts with 0xF0 and more comes before 0xEE and 0xEF.
bool java_order(const Row &a, const Row &b) {
  auto rank = [](u8 c) { return c == 0xEE || c == 0xEF ? c + 0x20 : c; };
  return std::lexicographical_compare(a.name.begin(), a.name.end(), b.name.begin(), b.name.end(), [&](u8 x, u8 y) { return rank(x) < rank(y); });
}
// Tenths, with one digit after the point.
char *print(char *w, i32 v) {
  if (v < 0) *w++ = '-', v = -v;
  w = std::to_chars(w, w + 4, v / 10).ptr;
  return *w++ = '.', *w++ = '0' + v % 10, w;
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 2) return fprintf(stderr, "usage: rows FILE\n"), 2;
  File file(argv[1]);
  cpu_set_t cpus; // the processors this process may use
  const int threads = sched_getaffinity(0, sizeof cpus, &cpus) ? sysconf(_SC_NPROCESSORS_ONLN) : CPU_COUNT(&cpus);
  std::vector<std::unique_ptr<Table>> tables(threads);
  auto work = [&](int i) { file.work(*(tables[i] = std::make_unique<Table>())); };
  {
    std::vector<std::jthread> others;
    for (int i = 1; i < threads; i++) others.emplace_back(work, i);
    work(0);
  }
  std::vector<Row> all, rows;
  for (auto &t : tables) t->rows(all);
  // The threads' names joined, through a table of their hashes, and then sorted: each name only once.
  std::vector<u32> places(std::bit_ceil(2 * all.size() + 1024)); // in each the number of a row, plus one
  for (const Row &r : all) {
    u32 h = r.name.size();
    for (u8 c : r.name) h = (h ^ c) * FIRST_FACTOR;
    for (h ^= h >> 15;; h++) {
      u32 &place = places[h & (places.size() - 1)];
      if (!place) rows.push_back(r), place = rows.size();
      else if (rows[place - 1].name == r.name) rows[place - 1].total += r.total;
      else continue;
      break;
    }
  }
  std::sort(rows.begin(), rows.end(), java_order);
  std::vector<char> out(rows.size() * 140 + 16);
  char *w = out.data();
  *w++ = '{';
  for (u64 i = 0; i < rows.size(); i++) {
    if (i) *w++ = ',', *w++ = ' ';
    w = std::copy(rows[i].name.begin(), rows[i].name.end(), w);
    *w++ = '=', w = print(w, rows[i].total.min);
    *w++ = '/', w = print(w, rows[i].total.mean());
    *w++ = '/', w = print(w, rows[i].total.max);
  }
  *w++ = '}', *w++ = '\n';
  for (char *q = out.data(); q < w;) {
    ssize_t k = write(1, q, w - q);
    if (k < 0) fail("write");
    q += k;
  }
  _exit(0); // leaves the memory to the kernel
}
