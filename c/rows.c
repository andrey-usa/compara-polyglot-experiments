// One Billion Row Challenge: lowest, mean and highest temperature of every station.
// usage: rows FILE        build: clang -O3 -march=native -fno-pie -no-pie rows.c -o rows -lpthread   (needs AVX2 and BMI)
// The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
//
// Eight cursors ("lanes") walk through eight pieces of the input, and every round takes one row from each: their names are hashed, their numbers read
// and their sums updated in one go, with AVX2. The stages of neighbouring rounds overlap, so that a value has arrived by the time it is needed.
// No two names share a slot of the table, or hardly ever: the names met so far choose the hash's factor, or, if they are many, where each group of them goes.
// There are two ways to get at the file, and the program tries both and keeps the faster: copying it into a small buffer wins on AMD, mapping it on Intel.
#define _GNU_SOURCE
#include <fcntl.h>
#include <immintrin.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;
typedef __m256i V;
typedef __m128i X;
#define INLINE static inline __attribute__((always_inline))
#define APART static __attribute__((noinline))
#define unlikely(x) __builtin_expect(!!(x), 0)
#ifndef __clang__
#define __builtin_unpredictable(x) (x)
#endif

enum {
  SMALL = 15,    // log2 of the slots,
  LARGE = 17,    // and of more than
  MANY = 11000,  // so many names
  FEW = 600,     // up to so many, a good factor for the hash is enough to keep them apart
  GROUPS = 4096, // and more are moved in so many groups
  LONG_BITS = 16,
  LONGS = 1 << LONG_BITS,
  MAX_NAMES = 40000,
  UNIT = 8 << 20,   // what a thread takes from the file at a time,
  WINDOW = 1 << 20, // and what it copies of that at a time
  HUGE = 2 << 20,
  AHEAD = 384, // how far to prefetch in a mapped file: the table's cache misses make the processor's own prefetching lose its way
  PIECE = 70000, // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
  BIAS = 1000, // keeps the sums above zero
  SUM_BITS = 36,
  CALM = 256,  // after so many rounds without a surprise the quick loop is tried
  QUICK = 1024, // and how many it runs before its places in the file are kept
  ROW = 33,    // the most that a round takes of a lane, except for longer rows, which it counts
};
#define MUL 0x9E3779B1u // the first factor

typedef struct {
  u64 sum; // of (t + 1000) << 32 | (1000 - t), which gives the sum of t and the count: see flush. With `move`: count << 36 | sum of (t + 1000)
  i32 min; // lowest of t + 1000 and of 1000 - t; with `move` of -(t + 1000)
  i32 neg;
} Acc;
typedef struct {
  u8 key[32]; // a name of up to 27 bytes, or the stand-in of a longer one
  Acc acc[2]; // lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second, so two rows of one station can be added at once
} Slot;
typedef struct {
  u8 name[128]; // with zeros after its end; all zeros: a free entry
} Long;
typedef struct {
  u64 n;
  i64 sum;
  i32 min, max;
} Total;
typedef struct {
  u8 *base;
  Long *longs;
  u32 n, nlong, bits, factor;
  u32 *move;            // what is added to the slots of each group of names (by exclusive or); 0: nothing is
  u32 clashes, patience; // rows that were not where their hash says, since the last arrangement, and how many are put up with
  u32 *used;
  Total *totals;
  i32 wait, waits; // rounds to go without a surprise before the quick loop is tried again
  int wide;        // a name of 27 bytes is known, for which it can't be used
  const u8 *p[8], *end[8];
} Table;

static const u8 FIRST[64] __attribute__((aligned(64))) = {[0 ... 31] = 0xff}; // FIRST + 32 - n keeps the first n of 32 bytes
static const u8 FIRST128[256] __attribute__((aligned(64))) = {[0 ... 127] = 0xff};

// Has the value computed here, not where it is used: the compiler would let it wait in memory.
#define HOLD(x) __asm__("" : "+r"(x))
#define HOLD_VECTOR(x) __asm__("" : "+x"(x))

static void fail(const char *why) {
  perror(why);
  exit(1);
}
// Zeroed memory that starts at a multiple of 2 MB, `lead` bytes after the start of the mapping at least.
static u8 *reserve(u64 n, u64 lead) {
  u8 *m = mmap(0, n + lead + HUGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (m == MAP_FAILED) fail("mmap");
  return (u8 *)(((u64)m + lead + HUGE - 1) & -(u64)HUGE);
}

INLINE V load(const void *p) { return _mm256_loadu_si256(p); }
INLINE int same(V a, V b) {
  V x = _mm256_xor_si256(a, b);
  return _mm256_testz_si256(x, x);
}
INLINE u64 word(const u8 *p) {
  u64 w;
  memcpy(&w, p, 8);
  return w;
}
// A bit for the ';' of the row and one for its end, if they are among these 32 bytes.
INLINE u32 ends(V x) {
  const V t = _mm256_broadcastsi128_si256(_mm_setr_epi8(1, 0, 0, 0, 0, 0, 0, 0, 0, 0, '\n', ';', 0, 0, 0, 0));
  return _mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_shuffle_epi8(t, x), x));
}
// The first n bytes; table: FIRST + 32.
INLINE V keep(V x, const u8 *table, u32 n) {
  i64 z = -(i64)n;
  HOLD(z); // else a subtraction that needs one more register
  return _mm256_and_si256(x, load(table + z));
}
INLINE V first(V x, u32 n) { return keep(x, FIRST + 32, n); }
// The first 16 bytes of four names, folded into eight each.
INLINE V fold(V a, V c, V b, V d) {
  V x = _mm256_inserti128_si256(a, _mm256_castsi256_si128(b), 1), y = _mm256_inserti128_si256(c, _mm256_castsi256_si128(d), 1);
  return _mm256_xor_si256(_mm256_unpacklo_epi64(x, y), _mm256_unpackhi_epi64(x, y));
}
INLINE V quads(const u8 *a, const u8 *c, const u8 *b, const u8 *d) {
  __m128d x = _mm_loadh_pd(_mm_load_sd((double *)a), (double *)c), y = _mm_loadh_pd(_mm_load_sd((double *)b), (double *)d);
  return _mm256_castpd_si256(_mm256_insertf128_pd(_mm256_castpd128_pd256(x), y, 1));
}
// The eight bytes before the '\n' of four rows, given the starts of the next rows: a c b d.
INLINE V ends_of(const u8 *a, const u8 *b, const u8 *c, const u8 *d) {
#define TWO(a, b) _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((X *)(a - 17))), _mm_loadu_si128((X *)(b - 17)), 1)
  return _mm256_unpackhi_epi64(TWO(a, b), TWO(c, d));
}
#define DWORDS(a, b, i) _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b), i))
#define AT(i) (((i) & 1) * 4 + ((i) >> 1)) // where lane i stands in the vectors: 0 2 4 6 1 3 5 7

// Another place for a key whose first 16 bytes many names share: from all of its bytes.
static u32 elsewhere(V k) {
  u8 b[32];
  _mm256_storeu_si256((V *)b, k);
  u64 h = 0;
  for (int i = 0; i < 32; i += 8) h = (h ^ word(b + i)) * 0x9E3779B97F4A7C15, h ^= h >> 32;
  return h;
}
INLINE u32 folded(V k) {
  X q = _mm256_castsi256_si128(k);
  u64 w = _mm_cvtsi128_si64(q) ^ _mm_extract_epi64(q, 1);
  return (u32)w ^ (u32)(w >> 32) << 5;
}
INLINE u32 group(u32 x) { return (x ^ x >> 15) & (GROUPS - 1); }
// The offset of the slot of this key; a new key gets one.
APART u32 find(Table *t, V k) {
  u32 mask = ((1u << t->bits) - 1) << 6, x = folded(k) * t->factor, h = x >> (26 - t->bits) & mask;
  if (t->move) h ^= t->move[group(x)];
  for (int tries = 1;; h = tries++ == 8 ? elsewhere(k) & mask : (h + 64) & mask) {
    Slot *s = (Slot *)(t->base + h);
    V key = _mm256_load_si256((V *)s->key);
    if (same(key, k)) return h;
    if (!_mm256_testz_si256(key, key)) continue;
    if (t->n == MAX_NAMES) fail("too many names");
    _mm256_store_si256((V *)s->key, k);
    s->acc[0] = s->acc[1] = (Acc){0, INT32_MAX, INT32_MAX};
    t->wide |= !s->key[31] && s->key[26];
    t->used[t->n] = h;
    t->totals[t->n++] = (Total){0, 0, 9999, -9999};
    return h;
  }
}
// The factor that puts the fewest of these names in the slot of another.
static u32 best_factor(const Slot *old, u32 n, u32 bits) {
  u8 *taken = malloc(1 << bits);
  u32 best = MUL, least = ~0u, f = MUL;
  for (int tries = 0; tries < 100 && least; tries++, f = f * 0x915F77F5u | 1) {
    u32 clashes = 0;
    memset(taken, 0, 1 << bits);
    for (u32 i = 0; i < n && clashes < least; i++) clashes += taken[folded(load(old[i].key)) * f >> (32 - bits)]++ > 0;
    if (clashes < least) least = clashes, best = f;
  }
  free(taken);
  return best;
}
// For each group of names, how far to move its slots so that no two names share one: first the large groups, while there is room.
static u32 *best_moves(const Slot *old, u32 n, u32 bits, u32 f) {
  static __thread u32 move[GROUPS] __attribute__((aligned(64)));
  u32 *start = calloc(GROUPS + 2, 4), *at = malloc(n * 4), largest = 0;
  u8 *taken = calloc(1 << bits, 1);
  for (u32 i = 0; i < n; i++) start[group(folded(load(old[i].key)) * f) + 2]++;
  for (u32 g = 2; g < GROUPS + 2; g++) {
    if (start[g] > largest) largest = start[g];
    start[g] += start[g - 1];
  }
  for (u32 i = 0; i < n; i++) {
    u32 x = folded(load(old[i].key)) * f;
    at[start[group(x) + 1]++] = x >> (32 - bits);
  }
  for (u32 size = largest < 32 ? largest : 32; size; size--)
    for (u32 g = 0; g < GROUPS; g++) {
      u32 a = start[g], b = start[g + 1], best = 0, least = ~0u;
      if (size < 32 ? b - a != size : b - a < size) continue;
      for (u32 m = 0, tries = 0; tries < 256 && least; tries++, m = (m + 0x2F35) & ((1u << bits) - 1)) {
        u32 clashes = 0;
        for (u32 i = a; i < b; i++) clashes += taken[at[i] ^ m];
        if (clashes < least) least = clashes, best = m;
      }
      for (u32 i = a; i < b; i++) taken[at[i] ^ best] = 1;
      move[g] = best << 6;
    }
  free(start), free(at), free(taken);
  return move;
}
// Moves the sums to the totals, before one can run over. With n rows and x the sum of their t + 1000, a sum is x * 2^32 + 2000 * n - x:
// divided by 2^32 - 1 that gives x, and 2000 * n as the rest, as long as both are smaller, for 2.1 million rows. That form takes fewer instructions, but
// with many names it costs more to come by here so often: a table with `move` has the count above the sum, good for a hundred million rows.
static void flush(Table *t) {
  for (u32 i = 0; i < t->n; i++) {
    Total *s = &t->totals[i];
    Acc *a = ((Slot *)(t->base + t->used[i]))->acc;
    for (int j = 0; j < 2; j++) {
      if (!a[j].sum) continue;
      u64 sum = a[j].sum;
      i64 x = t->move ? sum & ((1ull << SUM_BITS) - 1) : sum / UINT32_MAX, n = t->move ? sum >> SUM_BITS : sum % UINT32_MAX / (2 * BIAS);
      s->n += n;
      s->sum += x - n * BIAS;
      if (a[j].min - BIAS < s->min) s->min = a[j].min - BIAS;
      if ((t->move ? -BIAS : BIAS) - a[j].neg > s->max) s->max = (t->move ? -BIAS : BIAS) - a[j].neg;
      a[j] = (Acc){0, INT32_MAX, INT32_MAX};
    }
  }
}
// Gives the names known by now places without clashes: a name that isn't where its hash says costs far more than another.
APART __attribute__((cold)) void arrange(Table *t) {
  u32 n = t->n;
  flush(t); // `move` changes the form of the sums
  Slot *old = aligned_alloc(64, n * sizeof(Slot));
  Total *totals = malloc(n * sizeof(Total));
  memcpy(totals, t->totals, n * sizeof(Total));
  for (u32 i = 0; i < n; i++) {
    Slot *s = (Slot *)(t->base + t->used[i]);
    old[i] = *s;
    memset(s, 0, sizeof(Slot));
  }
  t->bits = n > MANY ? LARGE : SMALL;
  t->factor = n > FEW ? MUL : best_factor(old, n, t->bits);
  t->move = n > FEW ? best_moves(old, n, t->bits, t->factor) : 0;
  t->n = 0;
  for (u32 i = 0; i < n; i++) memcpy(((Slot *)(t->base + find(t, load(old[i].key))))->acc, old[i].acc, sizeof old[i].acc);
  memcpy(t->totals, totals, n * sizeof(Total));
  free(old), free(totals);
}
APART __attribute__((cold)) void new_long(Table *t, Long *s, const u8 *p, u32 n) {
  if (++t->nlong == LONGS / 2) fail("too many names");
  memcpy(s->name, p, n);
}
// Another place for a long name whose first 16 and last 8 bytes many names share: from all of its bytes.
APART __attribute__((cold)) u32 elsewhere_long(V r, V b, V c, V d) {
  V v[4] = {r, b, c, d};
  u64 w[16], h = 0;
  memcpy(w, v, 128);
  for (int i = 0; i < 16; i++) h = (h ^ w[i]) * 0x9E3779B97F4A7C15, h ^= h >> 32;
  return h & (LONGS - 1);
}
// A row of more than 32 bytes, its first in r. Returns the key that stands in for its name; *e becomes the offset of its last byte.
INLINE V long_row(Table *t, const u8 *p, V r, u32 *e) {
  V b = load(p + 32), c = load(p + 64), d = load(p + 96);
  u64 lo = ends(r) | (u64)ends(b) << 32, hi = ends(c) | (u64)ends(d) << 32, n = _tzcnt_u64(lo) + (_tzcnt_u64(hi) & -(u64)!lo);
  *e = n + 3 + (_tzcnt_u32(~(u32)word(p + n + 1) & 0x10101000) >> 3);
  const u8 *m = FIRST128 + 128 - n;
  r = _mm256_and_si256(r, load(m)), b = _mm256_and_si256(b, load(m + 32)), c = _mm256_and_si256(c, load(m + 64)), d = _mm256_and_si256(d, load(m + 96));
  const u64 K = 0x9E3779B97F4A7C15;
  u64 hash = ((word(p) * K ^ word(p + 8)) * K ^ word(p + n - 8)) * K;
  for (u32 i = hash >> (64 - LONG_BITS), tries = 1;; i = tries++ == 8 ? elsewhere_long(r, b, c, d) : (i + 1) & (LONGS - 1)) {
    Long *s = &t->longs[i];
    // The second half of the entry is looked at only for a name that has one, which spares a cache miss: else an entry that is the same so far has ended, too.
    const u8 *rest = __builtin_unpredictable(n < 64) ? FIRST128 + 128 : s->name + 64;
    HOLD(rest);
    V x = _mm256_or_si256(_mm256_xor_si256(load(s->name), r), _mm256_xor_si256(load(s->name + 32), b));
    V y = _mm256_or_si256(_mm256_xor_si256(load(rest), c), _mm256_xor_si256(load(rest + 32), d));
    x = _mm256_or_si256(x, y);
    if (unlikely(!_mm256_testz_si256(x, x))) {
      if (word(s->name)) continue;
      new_long(t, s, p, n);
    }
    // made here and not kept in the entry, so that nothing has to wait for it
    return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_insert_epi32(_mm_cvtsi64_si128(hash), i, 2)), _mm_insert_epi8(_mm_setzero_si128(), 1, 15), 1);
  }
}
APART V key_at(Table *t, const u8 *p, u32 *e) {
  V r = load(p);
  u32 m = ends(r);
  *e = _tzcnt_u32(m & (m - 1));
  return *e == 32 ? long_row(t, p, r, e) : first(r, _tzcnt_u32(m));
}
// One row, without the vectors. Returns the start of the next.
APART const u8 *one_row(Table *t, const u8 *p) {
  u32 e, h = find(t, key_at(t, p, &e));
  p += e;
  i32 v = (p[-3] - '0') * 10 + p[-1] - '0', negative = p[-4] == '-';
  if (!negative && p[-4] != ';') v += (p[-4] - '0') * 100, negative = p[-5] == '-';
  if (negative) v = -v;
  Acc *a = ((Slot *)(t->base + h))->acc;
  i32 x = BIAS + v, neg = t->move ? -x : BIAS - v;
  a->sum += t->move ? x | 1ull << SUM_BITS : (u64)x << 32 | neg;
  if (x < a->min) a->min = x;
  if (neg < a->neg) a->neg = neg;
  return p + 1;
}
// The start of the row that ends before p.
INLINE const u8 *row_before(const u8 *p) {
  for (p--;; p -= 32) {
    u32 m = _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(p - 32), _mm256_set1_epi8('\n')));
    if (m) return p - _lzcnt_u32(m);
  }
}
// Some name of the round is not where its hash says. The rows are `back` rows before p.
APART void lookup(Table *t, const u8 *const *p, int back, u32 *off) {
  u32 todo = 0, is_long = 0, e;
  t->clashes++;
  const u8 *q[8];
  V k[8];
  for (int i = 0; i < 8; i++) {
    q[i] = p[i];
    for (int j = 0; j < back; j++) q[i] = row_before(q[i]);
  }
  for (int i = 0; i < 8; i++) {
    V r = load(q[i]);
    u32 m = ends(r);
    is_long |= (u32)!(m & (m - 1)) << i;
    k[i] = first(r, _tzcnt_u32(m));
    todo |= (u32)!same(k[i], load(t->base + off[AT(i)])) << i;
  }
  for (todo |= is_long; todo; todo &= todo - 1) {
    u32 i = _tzcnt_u32(todo);
    off[AT(i)] = find(t, is_long >> i & 1 ? key_at(t, q[i], &e) : k[i]);
  }
}

// Rounds of eight rows, one per lane; every lane has at least ROW * rounds bytes left. The quick loop returns how many were done.
// fetch: of a mapped file; moved: with `move`.
// quick: without a branch for long rows. With a name of up to 26 bytes the end of the row is among the first 33, so if it isn't among the 32 it is the
// next. A longer name leads anywhere, but is in no slot while `wide` isn't set; on a name that isn't in its slot the quick loop ends. The hash comes before the temperatures: the other way round takes 3 to 6% longer.
INLINE i32 rounds_of_eight(Table *t, const i32 todo, const int fetch, const int moved, const int quick) {
  i32 rounds = todo;
  u8 *const base = t->base;
  u32 off[8] __attribute__((aligned(32))), groups[8] __attribute__((aligned(32)));
  const u8 *p0 = t->p[0], *p1 = t->p[1], *p2 = t->p[2], *p3 = t->p[3], *p4 = t->p[4], *p5 = t->p[5], *p6 = t->p[6], *p7 = t->p[7];
  const u8 *const table = FIRST + 32; // without PIE its address is a constant and takes no register
  const V factor = _mm256_set1_epi32(t->factor), shift = _mm256_set1_epi32(26 - t->bits), mask = _mm256_set1_epi32(((1u << t->bits) - 1) << 6);
  V k0, k1, k2, k3, k4, k5, k6, k7, x, d;

#define ALL (const u8 *[8]){p0, p1, p2, p3, p4, p5, p6, p7}
#define OFF(i) (*(volatile u32 *)&off[AT(i)])
// Find the ends of the name and of the row of a lane, keep the name, go to the next row.
#define SPLIT(i)                              \
  {                                           \
    if (fetch) _mm_prefetch(p##i + AHEAD, 3); \
    V r = load(p##i);                         \
    u32 m = ends(r), m2 = m & (m - 1);        \
    if (!quick && unlikely(!m2)) {            \
      u32 e;                                  \
      k##i = long_row(t, p##i, r, &e);        \
      rounds -= e >> 5;                       \
      p##i += (u64)e + 1;                     \
      HOLD(p##i);                             \
    } else {                                  \
      k##i = keep(r, table, _tzcnt_u32(m));   \
      if (quick) HOLD_VECTOR(k##i); /* else it is put off, past the way out */ \
      p##i += (u64)_tzcnt_u32(m2) + 1;        \
      HOLD(p##i);                             \
    }                                         \
  }
#define DIFFERS(i) _mm256_xor_si256(k##i, _mm256_load_si256((V *)(base + OFF(i))))
#define COMPARE(i)                        \
  d = _mm256_or_si256(d, DIFFERS(i));     \
  HOLD_VECTOR(d);
// To two accumulators at once.
#define ADD2(value, i, j)                                                                                        \
  {                                                                                                              \
    V v = value;                                                                                                 \
    X *a = (X *)(base + 32 + OFF(i)), *b = (X *)(base + 48 + OFF(j));                                            \
    V old = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_load_si128(a)), _mm_load_si128(b), 1);            \
    V new = _mm256_blend_epi32(_mm256_add_epi64(old, v), _mm256_min_epi32(old, v), 0xcc);                        \
    HOLD_VECTOR(new); /* else it is done in halves */                                                            \
    _mm_store_si128(a, _mm256_castsi256_si128(new));                                                             \
    _mm_store_si128(b, _mm256_extracti128_si256(new, 1));                                                        \
  }
// In the form of a table without `move`, and with it.
#define ADD_FEW                                                                                                              \
  {                                                                                                                      \
    V neg = _mm256_sub_epi32(_mm256_set1_epi32(BIAS), x);                                                                \
    x = _mm256_add_epi32(x, _mm256_set1_epi32(BIAS));                                                                    \
    V low = _mm256_unpacklo_epi32(x, neg);                                                                               \
    HOLD_VECTOR(low); /* else clang runs out of registers */                                                             \
    ADD2(_mm256_shuffle_epi32(low, 0x41), 0, 1)                                                                          \
    ADD2(_mm256_shuffle_epi32(low, 0xeb), 2, 3)                                                                          \
    V high = _mm256_unpackhi_epi32(x, neg);                                                                              \
    ADD2(_mm256_shuffle_epi32(high, 0x41), 4, 5)                                                                         \
    ADD2(_mm256_shuffle_epi32(high, 0xeb), 6, 7)                                                                         \
  }
#define ADD_MANY                                                                              \
  {                                                                                      \
    V one = _mm256_set1_epi32(1 << (SUM_BITS - 32)), neg = _mm256_sub_epi32(_mm256_setzero_si256(), x); \
    V s1 = _mm256_unpacklo_epi32(x, one), s2 = _mm256_unpackhi_epi32(x, one);            \
    V m1 = _mm256_unpacklo_epi32(x, neg), m2 = _mm256_unpackhi_epi32(x, neg);            \
    ADD2(_mm256_unpacklo_epi64(s1, m1), 0, 1)                                            \
    ADD2(_mm256_unpackhi_epi64(s1, m1), 2, 3)                                            \
    ADD2(_mm256_unpacklo_epi64(s2, m2), 4, 5)                                            \
    ADD2(_mm256_unpackhi_epi64(s2, m2), 6, 7)                                            \
  }
#define ADD if (moved) ADD_MANY else ADD_FEW

  SPLIT(0) SPLIT(1) SPLIT(2) SPLIT(3) SPLIT(4) SPLIT(5) SPLIT(6) SPLIT(7)
  for (;;) {
    // the hash of the names, as the offsets of their slots
    V a = fold(k0, k2, k1, k3), b = fold(k4, k6, k5, k7);
    V h = _mm256_xor_si256(DWORDS(a, b, 0x88), _mm256_slli_epi32(DWORDS(a, b, 0xdd), 5));
    h = _mm256_mullo_epi32(h, factor);
    const V g = _mm256_and_si256(_mm256_xor_si256(h, _mm256_srli_epi32(h, 15)), _mm256_set1_epi32(GROUPS - 1)); // as in group()
    h = _mm256_and_si256(_mm256_srlv_epi32(h, shift), mask);
    _mm256_store_si256((V *)off, h);
    if (moved) {
      _mm256_store_si256((V *)groups, g);
      __asm__("" : "+m"(off), "+m"(groups));
      for (int i = 0; i < 8; i++) {
        u32 o = t->move[groups[i]];
        HOLD(o);
        off[i] ^= o;
      }
    }
    __asm__("" : "+m"(off));

    // The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
    // c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
    if (moved) a = quads(p0 - 9, p2 - 9, p1 - 9, p3 - 9), b = quads(p4 - 9, p6 - 9, p5 - 9, p7 - 9);
    else a = ends_of(p0, p1, p2, p3), b = ends_of(p4, p5, p6, p7); // better with the quick loop, worse with many names
    V lo = DWORDS(a, b, 0x88), hi = DWORDS(a, b, 0xdd);
    // the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
    V s = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, '-' ^ ';', 0, 0));
    s = _mm256_cmpeq_epi32(_mm256_xor_si256(_mm256_shuffle_epi8(s, hi), _mm256_srli_epi32(lo, 24)), _mm256_set1_epi32('-'));
    V v = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0));
    v = _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, hi), _mm256_set1_epi32(0x01000a64));
    v = _mm256_madd_epi16(v, _mm256_or_si256(s, _mm256_set1_epi16(1)));
    x = moved ? _mm256_add_epi32(v, _mm256_set1_epi32(BIAS)) : v;

    d = DIFFERS(0);
    if (--rounds <= 0) break;
    SPLIT(0) COMPARE(1) SPLIT(1) COMPARE(2) SPLIT(2) COMPARE(3) SPLIT(3) COMPARE(4) SPLIT(4) COMPARE(5) SPLIT(5) COMPARE(6) SPLIT(6) COMPARE(7) SPLIT(7)
    if (unlikely(!_mm256_testz_si256(d, d))) {
      if (quick) return todo - 1 - rounds;
      lookup(t, ALL, 2, off);
    }
    ADD
  }
  COMPARE(1) COMPARE(2) COMPARE(3) COMPARE(4) COMPARE(5) COMPARE(6) COMPARE(7)
  if (!_mm256_testz_si256(d, d)) {
    if (quick) return todo - 1;
    lookup(t, ALL, 1, off);
  }
  ADD
  memcpy(t->p, ALL, sizeof t->p);
  return quick ? todo : 0; // else one more value to keep
}
#define RUN(name, ...) APART i32 name(Table *t, i32 rounds) { return rounds_of_eight(t, rounds, __VA_ARGS__); }
RUN(run, 0, 0, 0) RUN(run_fetching, 1, 0, 0) RUN(run_moved, 0, 1, 0) RUN(run_moved_fetching, 1, 1, 0)
RUN(quick_plain, 0, 0, 1) RUN(quick_fetching, 1, 0, 1)

// The start of the row that is n rows after the one at p.
INLINE const u8 *skip(const u8 *p, u32 n) {
  for (; n; p += 32) {
    u32 m = _mm256_movemask_epi8(_mm256_cmpeq_epi8(load(p), _mm256_set1_epi8('\n'))), here = __builtin_popcount(m);
    if (here < n) { n -= here; continue; }
    while (--n) m &= m - 1;
    return p + _tzcnt_u32(m) + 1;
  }
  return p;
}
// The first row that starts at p or later, or `to`: the last row may lack its '\n'.
INLINE const u8 *row_after(const u8 *p, const u8 *to) {
  const u8 *e = memchr(p - 1, '\n', to - p + 1);
  return e ? e + 1 : to;
}
// All rows that start in from..to. There is a '\n' before `from`, and there are 256 bytes after `to`.
APART void scan(Table *t, int fetch, const u8 *from, const u8 *to) {
  const u8 **p = t->p, **end = t->end, *next = from;
#define LEFT(i) (end[i] - p[i])
  for (int i = 0; i < 8; i++) p[i] = end[i] = to;
  for (;;) {
    for (int i = 0; i < 8; i++) {
      while (LEFT(i) < ROW) {
        while (p[i] < end[i]) p[i] = one_row(t, p[i]);
        if (next < to) {
          p[i] = row_after(next, to);
          end[i] = next = to - next > PIECE + PIECE / 2 ? next + PIECE : to;
          continue;
        }
        // nothing new: take half of the longest lane
        int j = 0;
        for (int l = 1; l < 8; l++) if (LEFT(l) > LEFT(j)) j = l;
        if (LEFT(j) < 1024) goto rest;
        p[i] = row_after(p[j] + LEFT(j) / 2, end[j]);
        end[i] = end[j];
        end[j] = p[i];
      }
    }
    i64 least = LEFT(0);
    for (int i = 1; i < 8; i++) if (LEFT(i) < least) least = LEFT(i);
    int quick = t->wait <= 0 && !t->wide && !t->move;
    i32 rounds = least / (quick ? ROW : 32);
    if (quick && rounds > QUICK) rounds = QUICK;
    u32 clashes = t->clashes;
    i32 done = (quick ? fetch ? quick_fetching : quick_plain : t->move ? fetch ? run_moved_fetching : run_moved : fetch ? run_fetching : run)(t, rounds);
    if (quick && done < rounds) { // the rows after those are for the other loop
      for (int i = 0; i < 8; i++) p[i] = skip(p[i], done);
      if (t->waits < 1 << 29) t->waits *= 2;
      t->wait = t->waits;
    } else if (!quick) t->wait = t->clashes == clashes ? t->wait - rounds : t->waits;
    if (t->clashes > t->patience) arrange(t), t->clashes = 0, t->patience *= 2;
  }
rest:
  for (int i = 0; i < 8; i++) while (p[i] < end[i]) p[i] = one_row(t, p[i]);
}
static int file;
static u64 size;
static int huge_pages;
static _Atomic u64 next_unit;

// Rows of the file that start in from..to, mapped at m, in place of the last ones. Not the whole file at once: the pages would pile up, and GitHub's
// machines slow a process with a large address space down.
static void look(Table *t, int fetch, u8 *m, u64 from, u64 to) {
  u64 lead = !from ? 0 : huge_pages ? HUGE : 4096, end = to + 4096 < size ? to + 4096 : size;
  if (mmap(m - lead, end - from + lead, PROT_READ, MAP_PRIVATE | MAP_FIXED, file, from - lead) == MAP_FAILED) fail("mmap");
  // zeros after the end of the file, also where that is the end of a page
  if (end == size && mmap(m + ((end - from + 4095) & -4096ull), 4096, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) fail("mmap");
  scan(t, fetch, m, m + (to - from));
}
// Rows of the file that start in from..last, read into a buffer that fits the cache.
static void copy(Table *t, u8 *b, u64 from, u64 last) {
  for (; from < last; from += WINDOW) {
    u64 to = from + WINDOW < last ? from + WINDOW : last, lead = from ? 64 : 0, want = lead + to - from + 256, n = 0;
    for (i64 k; n < want && (k = pread(file, b - lead + n, want - n, from - lead + n)); n += k)
      if (k < 0) fail("read");
    if (n < lead + to - from) fail("the file shrank");
    memset(b - lead + n, 0, want - n);
    scan(t, 0, b, b + (to - from));
  }
}
static i64 now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ll + t.tv_nsec;
}
// Takes units of the file until none is left.
static void *work(void *arg) {
  Table *t = arg;
  u64 slots = sizeof(Slot) << LARGE, bytes = slots + sizeof(Long) * LONGS, done = 0;
  t->base = reserve(bytes, 0);
  madvise(t->base, bytes, MADV_HUGEPAGE);
  t->longs = (Long *)(t->base + slots);
  t->bits = SMALL, t->factor = MUL, t->patience = 500, t->wait = t->waits = CALM;
  t->used = malloc(MAX_NAMES * sizeof *t->used);
  t->totals = malloc(MAX_NAMES * sizeof *t->totals);
  u8 *m = reserve(UNIT + HUGE, HUGE), *b = reserve(2 * HUGE, 0);
  madvise(b, 2 * HUGE, MADV_HUGEPAGE);
  b += 4096;
  m[-1] = b[-1] = '\n';
  i64 best[2] = {INT64_MAX, INT64_MAX}; // shortest time for a unit, each way
  for (int tried = 0;; tried++) {
    u64 from = atomic_fetch_add_explicit(&next_unit, UNIT, memory_order_relaxed), to = from + UNIT < size ? from + UNIT : size;
    if (from >= size) break;
    // Two ways: mapped with prefetching, or copied. On huge pages mapping always wins, there the other way is without prefetching.
    // The first unit fills the table and does not count, the next four are tried in turn. It starts with mapping: then each timed one also frees the last.
    int fetch = tried < 5 ? !(tried & 1) : best[1] < best[0];
    i64 start = tried < 5 ? now() : 0;
    if (fetch || huge_pages) look(t, fetch, m, from, to);
    else copy(t, b, from, to);
    if (tried > 0 && tried < 5) {
      i64 time = now() - start;
      if (time < best[fetch]) best[fetch] = time;
    }
    if ((done += UNIT) >= (t->move ? 128 << 20 : 2 * UNIT)) flush(t), done = 0; // 2 units: at most 2.8 million rows, half of them in each sum
  }
  flush(t);
  return 0;
}

typedef struct {
  const u8 *name;
  u32 len;
  Total t;
} Row;
// By UTF-16 units, as Java orders strings: what UTF-8 starts with 0xF0 and more comes before 0xEE and 0xEF.
static int rank(u8 c) { return c == 0xEE || c == 0xEF ? c + 0x20 : c; }
static int java_order(const void *a, const void *b) {
  const Row *x = a, *y = b;
  for (u32 i = 0; i < x->len && i < y->len; i++)
    if (x->name[i] != y->name[i]) return rank(x->name[i]) - rank(y->name[i]);
  return (int)x->len - (int)y->len;
}
// The mean in tenths, half up, as the Java baseline and the winning entry; in steps, so that no fused
// multiply-add changes a tie.
static i32 mean(const Total *t) {
  double x = t->sum / 10.0 / t->n;
  x *= 10.0;
  double f = __builtin_floor(x); // not floor(x + 0.5): that sum rounds 0.49999999999999994 up to 1
  return x - f >= 0.5 ? f + 1.0 : f;
}
// Tenths, with one digit after the point.
static char *print(char *w, i32 v) {
  if (v < 0) *w++ = '-', v = -v;
  if (v > 999) *w++ = '0' + v / 1000;
  if (v > 99) *w++ = '0' + v / 100 % 10;
  *w++ = '0' + v / 10 % 10, *w++ = '.', *w++ = '0' + v % 10;
  return w;
}

int main(int argc, char **argv) {
  struct stat st;
  if (argc != 2) return fprintf(stderr, "usage: rows FILE\n"), 2;
  if ((file = open(argv[1], O_RDONLY)) < 0 || fstat(file, &st)) fail(argv[1]);
  size = st.st_size;
  huge_pages = st.st_blksize >= HUGE; // what a tmpfs with huge pages says
  cpu_set_t cpus; // the processors this process may use: evaluate.sh runs under numactl --physcpubind=0-7
  int threads = sched_getaffinity(0, sizeof cpus, &cpus) ? sysconf(_SC_NPROCESSORS_ONLN) : CPU_COUNT(&cpus);
  Table *tables = calloc(threads, sizeof(Table));
  pthread_t *ids = malloc(threads * sizeof(pthread_t));
  for (int i = 1; i < threads; i++) if (pthread_create(&ids[i], 0, work, &tables[i])) fail("thread");
  work(&tables[0]);
  u32 n = tables[0].n, m = 0;
  for (int i = 1; i < threads; i++) pthread_join(ids[i], 0), n += tables[i].n;

  // The threads' names joined, through a table of their hashes, and then sorted: each name only once.
  u32 places = 1024;
  while (places < 2 * n) places *= 2;
  Row *rows = malloc((n + 1) * sizeof(Row));
  u32 *at = calloc(places, sizeof *at); // the number of a row, plus one
  for (int i = 0; i < threads; i++)
    for (u32 j = 0; j < tables[i].n; j++) {
      const u8 *name = tables[i].base + tables[i].used[j];
      if (name[31]) name = tables[i].longs[*(u32 *)(name + 8)].name;
      u32 len = strlen((char *)name), h = len;
      for (u32 k = 0; k < len; k++) h = (h ^ name[k]) * MUL;
      for (h ^= h >> 15;; h++) {
        u32 *place = &at[h & (places - 1)];
        if (!*place) {
          rows[m++] = (Row){name, len, tables[i].totals[j]};
          *place = m;
          break;
        }
        Row *r = &rows[*place - 1];
        if (r->len != len || memcmp(r->name, name, len)) continue;
        Total *a = &r->t, *b = &tables[i].totals[j];
        a->n += b->n, a->sum += b->sum;
        if (b->min < a->min) a->min = b->min;
        if (b->max > a->max) a->max = b->max;
        break;
      }
    }
  qsort(rows, m, sizeof(Row), java_order);
  char *out = malloc(m * 140ull + 16), *w = out;
  *w++ = '{';
  for (u32 i = 0; i < m; i++) {
    const Row *q = &rows[i];
    if (i) *w++ = ',', *w++ = ' ';
    memcpy(w, q->name, q->len), w += q->len;
    *w++ = '=', w = print(w, q->t.min);
    *w++ = '/', w = print(w, mean(&q->t));
    *w++ = '/', w = print(w, q->t.max);
  }
  *w++ = '}', *w++ = '\n';
  for (char *q = out; q < w;) {
    ssize_t k = write(1, q, w - q);
    if (k < 0) fail("write");
    q += k;
  }
  _exit(0); // leaves the memory to the kernel
}
