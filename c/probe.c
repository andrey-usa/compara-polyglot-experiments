// One Billion Row Challenge: lowest, mean and highest temperature of every station.
// usage: rows FILE        build: clang -O3 -march=native -fno-pie -no-pie rows.c -o rows -lpthread   (needs AVX2 and BMI)
// The input has to follow the rules of the challenge: a malformed row is not noticed and gives a wrong result.
//
// Eight cursors ("lanes") walk through eight pieces of the input, and every round takes one row from each: their names are hashed, their numbers read
// and their sums updated in one go, with AVX2. The stages of neighbouring rounds overlap, so that a value has arrived by the time it is needed.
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
#include <sys/wait.h>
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

enum {
#ifndef SB
#define SB 17
#endif
  LARGE = 17, // log2 of the slots
  SMALL = 15,
  MANY = 11000,
  FEW = 600,
  GROUPS = 4096,
#ifndef LB
#define LB 16
#endif
  LONG_BITS = LB,
  LONGS = 1 << LONG_BITS,
  MAX_NAMES = 40000,
#ifndef U
#define U 8
#endif
  UNIT = U << 20,   // what a thread takes from the file at a time,
#ifndef WK
#define WK 1024
#endif
  WINDOW = WK << 10, // and what it copies of that at a time
  HUGE = 2 << 20,
  AHEAD = 384, // how far to prefetch in a mapped file: the table's cache misses make the processor's own prefetching lose its way
  PIECE = WK < 1024 ? WINDOW / 8 - WINDOW / 64 : 70000, // what a lane gets at a time; no power of two, or the lanes would compete for the same cache sets
  SUM_BITS = 36,
  BIAS = 1000, // keeps the sums above zero
};
#define MUL 0x9E3779B1u
#ifndef PAT
#define PAT 500
#endif

typedef struct {
  u64 sum; // count << 36 | sum of (t + 1000)
  i32 min; // lowest of t + 1000 and of -(t + 1000)
  i32 neg;
} Acc;
typedef struct {
  u8 key[32]; // a name of up to 27 bytes, or the stand-in of a longer one
  Acc acc[2]; // lanes 0, 2, 4, 6 use the first and 1, 3, 5, 7 the second, so two rows of one station can be added at once
} Slot;
typedef struct {
  u8 name[128]; // padded with zeros; empty: a free entry
} Long;
typedef struct {
  u64 n;
  i64 sum;
  i32 min, max;
} Total;
typedef struct {
  u8 *base;
  Long *longs;
  u32 n, nlong, bits, factor, slow, patience, strict, moved;
  u32 *move;
  u32 *used;
  Total *totals;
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
INLINE u32 line_end(V x) {
  V c = _mm256_cmpeq_epi8(x, _mm256_set1_epi8('\n'));
#ifdef HV
  HOLD_VECTOR(c);
#endif
  u32 m = _mm256_movemask_epi8(c);
  HOLD(m);
  return m;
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
#if defined BQ
  V e = _mm256_set1_epi64x(word(a)), f = _mm256_set1_epi64x(word(b));
  V g = _mm256_blend_epi32(e, _mm256_set1_epi64x(word(c)), 0x0c), h = _mm256_blend_epi32(f, _mm256_set1_epi64x(word(d)), 0xc0);
  HOLD_VECTOR(g); HOLD_VECTOR(h);
  return _mm256_blend_epi32(g, h, 0xf0);
#elif defined BQ2
  X e = _mm_loadl_epi64((X *)a), f = _mm_loadl_epi64((X *)b);
  e = _mm_castpd_si128(_mm_loadh_pd(_mm_castsi128_pd(e), (double *)c));
  V h = _mm256_blend_epi32(_mm256_set1_epi64x(word(b)), _mm256_set1_epi64x(word(d)), 0xc0);
  HOLD_VECTOR(h);
  return _mm256_blend_epi32(_mm256_castsi128_si256(e), h, 0xf0);
#endif
  __m128d x = _mm_loadh_pd(_mm_load_sd((double *)a), (double *)c), y = _mm_loadh_pd(_mm_load_sd((double *)b), (double *)d);
  return _mm256_castpd_si256(_mm256_insertf128_pd(_mm256_castpd128_pd256(x), y, 1));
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
// Loose keys: a name with what follows it up to four bytes before the end of the row, that is "name", "name;" or "name;-", each with a slot of its own.
// Then only the end of the row has to be searched for. With many names there are too many slots for the cache; then the keys are strict, just the names.
INLINE u32 ends(V x);
INLINE V first(V x, u32 n);
INLINE u32 semicolon(V k) { return _tzcnt_u32(_mm256_movemask_epi8(_mm256_cmpeq_epi8(k, _mm256_set1_epi8(';')))); }
INLINE int is_standin(V k) { return _mm256_extract_epi8(k, 31); }
// 1 for a loose key without ';': long names would share a slot with and without it
INLINE u32 bare(V k) { return is_standin(k) ? _mm256_extract_epi8(k, 12) : semicolon(k) == 32; }
INLINE u32 place(Table *t, u32 w) {
  u32 x = w * t->factor, h = x >> (26 - t->bits) & ((1u << t->bits) - 1) << 6;
  return t->moved ? h ^ t->move[(x ^ x >> 15) & (GROUPS - 1)] : h;
}
static u32 folded(Table *t, V k) {
  X q = _mm256_castsi256_si128(k);
  u64 w = _mm_cvtsi128_si64(q) ^ _mm_extract_epi64(q, 1);
  return ((u32)w ^ (u32)(w >> 32) << 5) ^ (t->strict ? 0 : bare(k) * 0xff);
}
// The offset of the slot of this key; a new key gets one.
APART u32 find(Table *t, V k) {
  u32 mask = ((1u << t->bits) - 1) << 6, h = place(t, folded(t, k));
  for (int tries = 1;; h = tries++ == 8 ? elsewhere(k) & mask : (h + 64) & mask) {
    Slot *s = (Slot *)(t->base + h);
    V key = _mm256_load_si256((V *)s->key);
    if (same(key, k)) return h;
    if (!_mm256_testz_si256(key, key)) continue;
    if (t->n == MAX_NAMES) fail("too many names");
    _mm256_store_si256((V *)s->key, k);
    s->acc[0] = s->acc[1] = (Acc){0, INT32_MAX, INT32_MAX};
    t->used[t->n] = h;
    t->totals[t->n++] = (Total){0, 0, 9999, -9999};
    return h;
  }
}
typedef struct {
  V key;
  Total t;
} Known;
static void flush(Table *t);
static u32 empty(Table *t, Known *k) {
  for (u32 i = 0; i < t->n; i++) {
    Slot *s = (Slot *)(t->base + t->used[i]);
    k[i] = (Known){load(s->key), t->totals[i]};
    memset(s, 0, sizeof(Slot));
  }
  u32 n = t->n;
  t->n = 0;
  return n;
}
static void add_total(Total *a, const Total *b) {
  a->n += b->n, a->sum += b->sum;
  if (b->min < a->min) a->min = b->min;
  if (b->max > a->max) a->max = b->max;
}
static void fill(Table *t, const Known *k, u32 n) {
  for (u32 i = 0; i < n; i++) {
    u32 before = t->n, h = find(t, k[i].key), j = before;
    if (t->n == before) for (j = 0; t->used[j] != h; j++) {}
    add_total(&t->totals[j], &k[i].t);
  }
}
// Loose keys: the factor whose clashes concern the fewest rows.
static void best_factor(Table *t, const Known *k, u32 n) {
  static __thread uint16_t at[1 << LARGE];
  u32 f = MUL, best = MUL;
  u64 least = ~0ull;
  for (int tries = 0; tries < 100 && least; tries++, f = f * 0x915F77F5u | 1) {
    u64 cost = 0;
    u32 i = 0;
    for (; i < n && cost < least; i++) {
      u32 h = folded(t, k[i].key) * f >> (32 - t->bits);
      if (at[h]) { u64 a = k[i].t.n, b = k[at[h] - 1].t.n; cost += (a < b ? a : b); }
      at[h] = i + 1;
    }
    if (cost < least) least = cost, best = f;
    while (i--) at[folded(t, k[i].key) * f >> (32 - t->bits)] = 0;
  }
  t->factor = best;
}
// Strict keys: names are in groups, and the slots of a group move by its entry in `move`, chosen so that there are no clashes.
static void best_moves(Table *t, const Known *k, u32 n) {
  static __thread u8 taken[1 << LARGE];
  static __thread u32 start[GROUPS + 2], at[MAX_NAMES];
  memset(taken, 0, 1u << t->bits), memset(start, 0, sizeof start), memset(t->move, 0, GROUPS * sizeof *t->move);
#define HASH(i) (folded(t, k[i].key) * t->factor)
#define GROUP(x) (((x) ^ (x) >> 15) & (GROUPS - 1))
  for (u32 i = 0; i < n; i++) start[GROUP(HASH(i)) + 2]++;
  for (u32 g = 2, x = 0; g < GROUPS + 2; g++) start[g] = x += start[g];
  for (u32 i = 0; i < n; i++) { u32 x = HASH(i); at[start[GROUP(x) + 1]++] = x >> (32 - t->bits); }
  u32 largest = 0;
  for (u32 g = 0; g < GROUPS; g++) if (start[g + 1] - start[g] > largest) largest = start[g + 1] - start[g];
  for (u32 size = largest; size; size--) // the largest groups first, while there is room
    for (u32 g = 0; g < GROUPS; g++) {
      u32 a = start[g], b = start[g + 1], best = 0, least = ~0u;
      if (b - a != size) continue;
      for (u32 m = 0, tries = 0; tries < 256 && least; tries++, m = (m + 0x2F35) & ((1u << t->bits) - 1)) {
        u32 clashes = 0;
        for (u32 i = a; i < b; i++) clashes += taken[at[i] ^ m];
        if (clashes < least) least = clashes, best = m;
      }
      for (u32 i = a; i < b; i++) taken[at[i] ^ best] = 1;
      t->move[g] = best << 6;
    }
}
// Names clash, and that costs much: arranges the table for those known by now.
APART void arrange(Table *t) {
  flush(t);
  Known *k = aligned_alloc(32, 2 * (t->n + 1) * sizeof(Known)), *names = k + t->n + 1;
  u32 n = empty(t, k);
  if (!t->strict) {
    memcpy(names, k, n * sizeof(Known));
    for (u32 i = 0; i < n; i++) if (!is_standin(k[i].key)) names[i].key = first(k[i].key, semicolon(k[i].key)); else names[i].key = _mm256_insert_epi8(k[i].key, 0, 12);
    fill(t, names, n); // puts together those of the same name
    u32 m = empty(t, names);
    if (m > FEW) t->strict = 1, k = names, n = m;
  }
  if (n > (t->strict ? FEW : 3 * FEW)) t->moved = 1, t->bits = n > MANY ? LARGE : SMALL, t->factor = MUL, best_moves(t, k, n);
  else t->bits = t->strict ? SMALL : LARGE, best_factor(t, k, n);
  fill(t, k, n);
}
APART __attribute__((cold)) void new_long(Table *t, Long *s, const u8 *p, u32 n) {
  if (++t->nlong == LONGS) fail("too many names");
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
INLINE V long_row(Table *t, const u8 *p, V r, u32 *e, const int strict) {
  V b = load(p + 32), c = load(p + 64), d = load(p + 96);
  u64 lo = ends(r) | (u64)ends(b) << 32, hi = ends(c) | (u64)ends(d) << 32, n = _tzcnt_u64(lo) + (_tzcnt_u64(hi) & -(u64)!lo);
  *e = n + 3 + (_tzcnt_u32(~(u32)word(p + n + 1) & 0x10101000) >> 3);
  const int bare = !strict && *e - n == 4;
  const u8 *m = FIRST128 + 128 - n;
  r = _mm256_and_si256(r, load(m)), b = _mm256_and_si256(b, load(m + 32)), c = _mm256_and_si256(c, load(m + 64)), d = _mm256_and_si256(d, load(m + 96));
  const u64 K = 0x9E3779B97F4A7C15;
  u64 hash = ((word(p) * K ^ word(p + 8)) * K ^ word(p + n - 8)) * K;
  for (u32 i = hash >> (64 - LONG_BITS), tries = 1;; i = tries++ == 8 ? elsewhere_long(r, b, c, d) : (i + 1) & (LONGS - 1)) {
    Long *s = &t->longs[i];
    const u8 *rest = s->name + 64;
#ifndef NOSKIP
    // of a name of less than 64 bytes the second half is not looked at, which spares a cache miss: a stored name that is the same so far has ended, too
    if (__builtin_unpredictable(n < 64)) rest = FIRST128 + 128;
    HOLD(rest);
#endif
    V x = _mm256_or_si256(_mm256_xor_si256(load(s->name), r), _mm256_xor_si256(load(s->name + 32), b));
    V y = _mm256_or_si256(_mm256_xor_si256(load(rest), c), _mm256_xor_si256(load(rest + 32), d));
    x = _mm256_or_si256(x, y);
    if (unlikely(!_mm256_testz_si256(x, x))) {
      if (word(s->name)) continue;
      new_long(t, s, p, n);
    }
    // not loaded from the entry, so that the next step need not wait for it
    return _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_insert_epi8(_mm_insert_epi32(_mm_cvtsi64_si128(hash), i, 2), bare, 12)), _mm_insert_epi8(_mm_setzero_si128(),1,15), 1);
  }
}
APART V key_at(Table *t, const u8 *p, u32 *e) {
  V r = load(p);
  u32 m = ends(r);
  *e = _tzcnt_u32(m & (m - 1));
  return *e == 32 ? long_row(t, p, r, e, t->strict) : first(r, t->strict ? _tzcnt_u32(m) : *e - 4);
}
// One row, without the vectors. Returns the start of the next.
APART const u8 *one_row(Table *t, const u8 *p) {
  u32 e, h = find(t, key_at(t, p, &e));
  p += e;
  i32 v = (p[-3] - '0') * 10 + p[-1] - '0', negative = p[-4] == '-';
  if (!negative && p[-4] != ';') v += (p[-4] - '0') * 100, negative = p[-5] == '-';
  v = BIAS + (negative ? -v : v);
  Acc *a = ((Slot *)(t->base + h))->acc;
  a->sum += v | 1ull << SUM_BITS;
  if (v < a->min) a->min = v;
  if (-v < a->neg) a->neg = -v;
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
  t->slow++;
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
    k[i] = m & (m - 1) ? first(r, t->strict ? _tzcnt_u32(m) : _tzcnt_u32(m & (m - 1)) - 4) : r;
    todo |= (u32)!same(k[i], load(t->base + off[AT(i)])) << i;
  }
  for (todo |= is_long; todo; todo &= todo - 1) {
    u32 i = _tzcnt_u32(todo);
    off[AT(i)] = find(t, is_long >> i & 1 ? key_at(t, q[i], &e) : k[i]);
  }
}

// Rounds of eight rows, one per lane; every lane has at least 32 * rounds bytes left.
INLINE void rounds_of_eight(Table *t, i32 rounds, const int fetch, const int moved, const int strict) {
  u8 *const base = t->base;
  u32 off[8] __attribute__((aligned(32))), group[8] __attribute__((aligned(32)));
  const u32 *const move = t->move;
  const V factor = _mm256_set1_epi32(t->factor);
  const u8 *p0 = t->p[0], *p1 = t->p[1], *p2 = t->p[2], *p3 = t->p[3], *p4 = t->p[4], *p5 = t->p[5], *p6 = t->p[6], *p7 = t->p[7];
  const u8 *const table = FIRST + 32; // without PIE its address is a constant and takes no register
  const V shift = _mm256_set1_epi32(26 - t->bits), mask = _mm256_set1_epi32(((1u << t->bits) - 1) << 6);
  V k0, k1, k2, k3, k4, k5, k6, k7, x, d;

#define ALL (const u8 *[8]){p0, p1, p2, p3, p4, p5, p6, p7}
#define OFF(i) (*(volatile u32 *)&off[AT(i)])
// Find the ends of the name and of the row of a lane, keep the name, go to the next row.
#define SPLIT(i)                              \
  {                                           \
    if (fetch) _mm_prefetch(p##i + AHEAD, 3); \
    V r = load(p##i);                         \
    u32 m = strict ? ends(r) : line_end(r), m2 = strict ? m & (m - 1) : m;        \
    if (unlikely(!m2)) {                      \
      u32 e;                                  \
      k##i = long_row(t, p##i, r, &e, strict);        \
      rounds -= e >> 5;                       \
      p##i += (u64)e + 1;                     \
      HOLD(p##i);                             \
    } else {                                  \
      u64 e = _tzcnt_u32(m2);\
      k##i = keep(r, strict ? table : table + 4, strict ? _tzcnt_u32(m) : e);   \
      p##i += e + 1;        \
      HOLD(p##i);                             \
    }                                         \
  }
#define DIFFERS(i) _mm256_xor_si256(k##i, _mm256_load_si256((V *)(base + OFF(i))))
#define COMPARE(i)                        \
  d = _mm256_or_si256(d, DIFFERS(i));     \
  HOLD_VECTOR(d);

#ifdef SS
#define P(i) (((i) & 1) * 2 + ((i) >> 1 & 1) + ((i) >> 2) * 4)
#define ADD1(v, i, half) { u32 o = OFF(i); u64 w = *(volatile u64 *)&pair[P(i)]; *(u64 *)(base + o + 32 + 16 * half) += w; \
    X q = _mm_loadl_epi64((X *)&pair[8 + P(i)]); HOLD_VECTOR(q); q = _mm_min_epi32(q, _mm_loadl_epi64((X *)(base + o + 40 + 16 * half))); _mm_storel_epi64((X *)(base + o + 40 + 16 * half), q); }
#endif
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
#ifdef SS
#define ADD { \
    V one = _mm256_set1_epi32(1 << (SUM_BITS - 32)), neg = _mm256_sub_epi32(_mm256_setzero_si256(), x); \
    _mm256_store_si256((V*)&pair[0], _mm256_unpacklo_epi32(x, one)); _mm256_store_si256((V*)&pair[4], _mm256_unpackhi_epi32(x, one)); \
    _mm256_store_si256((V*)&pair[8], _mm256_unpacklo_epi32(x, neg)); _mm256_store_si256((V*)&pair[12], _mm256_unpackhi_epi32(x, neg)); \
    __asm__("" : "+m"(pair)); \
    ADD1(x,0,0) ADD1(x,1,1) ADD1(x,2,0) ADD1(x,3,1) ADD1(x,4,0) ADD1(x,5,1) ADD1(x,6,0) ADD1(x,7,1) }
#else
#define ADD                                                                              \
  {                                                                                      \
    V one = _mm256_set1_epi32(1 << (SUM_BITS - 32)), neg = _mm256_sub_epi32(_mm256_setzero_si256(), x); \
    V s1 = _mm256_unpacklo_epi32(x, one), s2 = _mm256_unpackhi_epi32(x, one);            \
    V m1 = _mm256_unpacklo_epi32(x, neg), m2 = _mm256_unpackhi_epi32(x, neg);            \
    ADD2(_mm256_unpacklo_epi64(s1, m1), 0, 1)                                            \
    ADD2(_mm256_unpackhi_epi64(s1, m1), 2, 3)                                            \
    ADD2(_mm256_unpacklo_epi64(s2, m2), 4, 5)                                            \
    ADD2(_mm256_unpackhi_epi64(s2, m2), 6, 7)                                            \
  }

#endif
  u64 pair[16] __attribute__((aligned(32)));
  SPLIT(0) SPLIT(1) SPLIT(2) SPLIT(3) SPLIT(4) SPLIT(5) SPLIT(6) SPLIT(7)
  for (;;) {
    // The temperatures, from the eight bytes before the end of the row: lo = .. .. .. c0, hi = c1 c2 '.' c4.
    // c1 is a digit, or '-' (then c0 is ';'), or ';' (then c0 belongs to the name).
    V a = quads(p0 - 9, p2 - 9, p1 - 9, p3 - 9), b = quads(p4 - 9, p6 - 9, p5 - 9, p7 - 9);
    V lo = DWORDS(a, b, 0x88), hi = DWORDS(a, b, 0xdd);
    // the sign: c0 as it is, or ';' turned into '-', or a byte that no name ends with
    V s = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, '-' ^ ';', 0, 0));
    s = _mm256_cmpeq_epi32(_mm256_xor_si256(_mm256_shuffle_epi8(s, hi), _mm256_srli_epi32(lo, 24)), _mm256_set1_epi32('-'));
    V v = _mm256_broadcastsi128_si256(_mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 0, 0, 0, 0, 0));
    v = _mm256_maddubs_epi16(_mm256_shuffle_epi8(v, hi), _mm256_set1_epi32(0x01000a64));
    v = _mm256_madd_epi16(v, _mm256_or_si256(s, _mm256_set1_epi16(1)));
    x = _mm256_add_epi32(v, _mm256_set1_epi32(BIAS));

    // the hash of the names, as the offsets of their slots
    a = fold(k0, k2, k1, k3), b = fold(k4, k6, k5, k7);
    V h = _mm256_xor_si256(DWORDS(a, b, 0x88), _mm256_slli_epi32(DWORDS(a, b, 0xdd), 5));
    if (!strict) h = _mm256_xor_si256(h, _mm256_cmpeq_epi8(hi, _mm256_set1_epi32(';')));
    h = _mm256_mullo_epi32(h, factor);
    if (moved) {
      V g = _mm256_and_si256(_mm256_xor_si256(h, _mm256_srli_epi32(h, 15)), _mm256_set1_epi32(GROUPS - 1));
      h = _mm256_and_si256(_mm256_srlv_epi32(h, shift), mask);
#ifdef GATHER
      h = _mm256_xor_si256(h, _mm256_i32gather_epi32((const int *)move, g, 4));
      _mm256_store_si256((V *)off, h);
#else
      _mm256_store_si256((V *)off, h);
      _mm256_store_si256((V *)group, g);
      __asm__("" : "+m"(off), "+m"(group));
      for (int i = 0; i < 8; i++) { u32 o = move[group[i]]; HOLD(o); off[i] ^= o; }
#endif
    } else {
      h = _mm256_and_si256(_mm256_srlv_epi32(h, shift), mask);
      _mm256_store_si256((V *)off, h);
    }
    __asm__("" : "+m"(off));

    d = DIFFERS(0);
    if (--rounds <= 0) break;
    SPLIT(0) COMPARE(1) SPLIT(1) COMPARE(2) SPLIT(2) COMPARE(3) SPLIT(3) COMPARE(4) SPLIT(4) COMPARE(5) SPLIT(5) COMPARE(6) SPLIT(6) COMPARE(7) SPLIT(7)
    if (unlikely(!_mm256_testz_si256(d, d))) lookup(t, ALL, 2, off);
    ADD
  }
  COMPARE(1) COMPARE(2) COMPARE(3) COMPARE(4) COMPARE(5) COMPARE(6) COMPARE(7)
  if (!_mm256_testz_si256(d, d)) lookup(t, ALL, 1, off);
  ADD
  memcpy(t->p, ALL, sizeof t->p);
}
#ifndef LOOSE
#define LOOSE 0
#endif
#define RUN(name, fetch, moved, strict) APART void name(Table *t, i32 rounds) { rounds_of_eight(t, rounds, fetch, moved, strict); }
RUN(run, 0, 0, !LOOSE) RUN(run_fetching, 1, 0, !LOOSE) RUN(run_moved, 0, 1, 1) RUN(run_moved_fetching, 1, 1, 1)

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
      while (LEFT(i) < 32) { // no round takes more of a lane than that, except for long rows, which it counts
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
    (t->moved ? fetch ? run_moved_fetching : run_moved : fetch ? run_fetching : run)(t, least / 32);
    // names that clash cost much; each time it has to be worth twice as much to begin anew
    if (t->slow > t->patience) arrange(t), t->slow = 0, t->patience *= 2;
  }
rest:
  for (int i = 0; i < 8; i++) while (p[i] < end[i]) p[i] = one_row(t, p[i]);
}
// Moves the sums to the totals, before a sum can run over.
static void flush(Table *t) {
  for (u32 i = 0; i < t->n; i++) {
    Total *s = &t->totals[i];
    Acc *a = ((Slot *)(t->base + t->used[i]))->acc;
    for (int j = 0; j < 2; j++) {
      i64 n = a[j].sum >> SUM_BITS;
      if (!n) continue;
      s->n += n;
      s->sum += (i64)(a[j].sum & ((1ull << SUM_BITS) - 1)) - n * BIAS;
      if (a[j].min - BIAS < s->min) s->min = a[j].min - BIAS;
      if (-a[j].neg - BIAS > s->max) s->max = -a[j].neg - BIAS;
      a[j].sum = 0;
    }
  }
}

#ifndef POP
#define POP 0
#endif
static int file;
static u64 size;
static int huge_pages;
static _Atomic u64 next_unit_, *next_unit_p = &next_unit_;
#define next_unit (*next_unit_p)

// Rows of the file that start in from..to, mapped at m, in place of the last ones. Not the whole file at once: the pages would pile up, and GitHub's
// machines slow a process with a large address space down.
static void look(Table *t, int fetch, u8 *m, u64 from, u64 to) {
  u64 lead = !from ? 0 : huge_pages ? HUGE : 4096, end = to + 4096 < size ? to + 4096 : size;
  if (mmap(m - lead, end - from + lead, PROT_READ, MAP_PRIVATE | MAP_FIXED | POP, file, from - lead) == MAP_FAILED) fail("mmap");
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
  t->strict = !LOOSE, t->bits = LOOSE ? LARGE : SMALL, t->factor = MUL, t->patience = PAT;
  t->move = (u32*)reserve(HUGE,0);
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
#ifdef WAY
    fetch = WAY;
#endif
    if (fetch || huge_pages) look(t, fetch, m, from, to);
    else copy(t, b, from, to);
    if (tried > 0 && tried < 5) {
      i64 time = now() - start;
      if (time < best[fetch]) best[fetch] = time;
    }
    if ((done += UNIT) >= 128 << 20) flush(t), done = 0;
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
// Half up, as the Java baseline and the winning entry; in steps, so that no fused
// multiply-add changes a tie.
static double mean(const Total *t) {
  double x = t->sum / 10.0 / t->n;
  x *= 10.0;
  double f = __builtin_floor(x); // not floor(x + 0.5): that sum rounds 0.49999999999999994 up to 1
  return (x - f >= 0.5 ? f + 1.0 : f) / 10.0;
}

int main(int argc, char **argv) {
  struct stat st;
  if (argc != 2) return fprintf(stderr, "usage: rows FILE\n"), 2;
  if ((file = open(argv[1], O_RDONLY)) < 0 || fstat(file, &st)) fail(argv[1]);
  size = st.st_size;
  huge_pages = st.st_blksize >= HUGE; // what a tmpfs with huge pages says
  cpu_set_t cpus; // the processors this process may use: evaluate.sh runs under numactl --physcpubind=0-7
  int threads = sched_getaffinity(0, sizeof cpus, &cpus) ? sysconf(_SC_NPROCESSORS_ONLN) : CPU_COUNT(&cpus);
#ifdef PROC
  typedef struct { u8 name[128]; Total t; } Out;
  u8 *shared = mmap(0, 4096 + threads * (4096 + MAX_NAMES * sizeof(Out)), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  next_unit_p = (void *)shared;
  pid_t pids[1024];
  int me = 0;
  for (int i = 1; i < threads; i++) if (!(pids[i] = fork())) { me = i; break; }
  Table *tables = calloc(1, sizeof(Table));
  work(&tables[0]);
  if (me) {
    u8 *o = shared + 4096 + me * (4096 + MAX_NAMES * sizeof(Out));
    *(u32 *)o = tables[0].n;
    Out *q = (Out *)(o + 4096);
    for (u32 j = 0; j < tables[0].n; j++) {
      u8 *name = tables[0].base + tables[0].used[j];
      if (!name[31] && semicolon(load(name)) < 32) name[semicolon(load(name))] = 0;
      if (name[31]) memcpy(q[j].name, tables[0].longs[*(u32 *)(name + 8)].name, 128); else memcpy(q[j].name, name, 32);
      q[j].t = tables[0].totals[j];
    }
    _exit(0);
  }
  u32 n = tables[0].n, m = 0;
  for (int i = 1; i < threads; i++) { int st; waitpid(pids[i], &st, 0); if (st) exit(1); n += *(u32 *)(shared + 4096 + i * (4096 + MAX_NAMES * sizeof(Out))); }
  Row *rows = malloc((n + 1) * sizeof(Row)), *r = rows;
  for (int i = 1; i < threads; i++) {
    u8 *o = shared + 4096 + i * (4096 + MAX_NAMES * sizeof(Out));
    Out *q = (Out *)(o + 4096);
    for (u32 j = 0; j < *(u32 *)o; j++) *r++ = (Row){q[j].name, strlen((char *)q[j].name), q[j].t};
  }
  threads = 1;
#else
  Table *tables = calloc(threads, sizeof(Table));
  pthread_t *ids = malloc(threads * sizeof(pthread_t));
  for (int i = 1; i < threads; i++) if (pthread_create(&ids[i], 0, work, &tables[i])) fail("thread");
  work(&tables[0]);
  u32 n = tables[0].n, m = 0;
  for (int i = 1; i < threads; i++) pthread_join(ids[i], 0), n += tables[i].n;

  Row *rows = malloc((n + 1) * sizeof(Row)), *r = rows;
#endif
  for (int i = 0; i < threads; i++)
    for (u32 j = 0; j < tables[i].n; j++, r++) {
      u8 *name = tables[i].base + tables[i].used[j];
      if (!name[31] && semicolon(load(name)) < 32) name[semicolon(load(name))] = 0;
      if (name[31]) name = tables[i].longs[*(u32 *)(name + 8)].name;
      *r = (Row){name, strlen((char *)name), tables[i].totals[j]};
    }
  qsort(rows, n, sizeof(Row), java_order);
  for (u32 i = 0; i < n; i++) {
    if (!m || java_order(&rows[m - 1], &rows[i])) {
      rows[m++] = rows[i];
      continue;
    }
    Total *a = &rows[m - 1].t, *b = &rows[i].t;
    a->n += b->n, a->sum += b->sum;
    if (b->min < a->min) a->min = b->min;
    if (b->max > a->max) a->max = b->max;
  }
  char *out = malloc(m * 140ull + 16), *w = out;
  *w++ = '{';
  for (u32 i = 0; i < m; i++) w += sprintf(w, "%s%.*s=%.1f/%.1f/%.1f", i ? ", " : "", rows[i].len, rows[i].name, rows[i].t.min / 10.0, mean(&rows[i].t), rows[i].t.max / 10.0);
  w += sprintf(w, "}\n");
  for (char *q = out; q < w;) {
    ssize_t k = write(1, q, w - q);
    if (k < 0) fail("write");
    q += k;
  }
  _exit(0); // leaves the memory to the kernel
}
